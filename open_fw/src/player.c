/*
 * Smartlink SL6801 OpenFW On-Device WAV & Cassini Timed-Word (`CWX1`) Player
 *
 * SPDX-License-Identifier: MIT
 */
#include <stdint.h>
#include "openfw.h"
#include "sl6801_regs.h"
#include "openfw_wav.h"
#include "openfw_mp3.h"
#include "openfw_m4a.h"
#include "openfw_cwx.h"
#include "openfw_player.h"
#include "openfw_browse_filter.h"
#include "openfw_mode_scratch.h"
#include "audio_out.h"
#if defined(OPENFW_BT_BLUEDROID) && OPENFW_BT_BLUEDROID && !(defined(OPENFW_HCI_PROBE) && OPENFW_HCI_PROBE)
/* BT=1 headphones hooks (docs/BT_A2DP_DESIGN.md §3.1 R-14, §6.6, §6.7): PA off while the headset plays, the wired
 * jack joins / leaves a headset file in output Headphones (route BOTH, no pause), AVRCP keys, headset events pause with
 * the snapshot rewind, bt_vol for the headset route. */
#include "../bt_port/bt_hp.h"
#include "openfw_i18n_bt.h"
int bt_lowbatt_poll(uint32_t now);   /* src/main.c (bt_port/bt_lowbatt.h): 1 = battery low, BT must stop */
/* src/main.c: headset session health ("HH" log line, field diagnostics): ev 0 = loop pass (rate-limited there),
 * 1 = paused, 2 = playing again, 3 = loop pass while paused or at the end (no line: the stream's silence pads are by
 * design then); hs = the key came from the headset (AVRCP), else from the device */
void bt_hp_health(uint32_t now, int ev, int hs);
#define PLAYER_HEALTH(now, ev, hs) bt_hp_health((now), (ev), (hs))
/* the player's state for the headset's AVRCP playback status (bt_hp_set_play_state, BT_HP_PLAY_*) */
#define PLAYER_PLAY_STATE(st) bt_hp_set_play_state(st)
#define PLAYER_BT 1
/* aout_spk_ok(): never on the headset alone, and in output Headphones never but on the fallback a play press allowed
 * (not for the jack's DAC); modes Speaker and Both: as before (route != BT). */
#define PA_SET(on) audio_pa_set((on) && aout_spk_ok())
/* With absolute volume the headset sets its own level: its PCM gain stays at unity (31), the DAC (output mode BOTH:
 * speaker or wired jack) keeps the player's volume; output Headphones' jack beside the headset never above the
 * wired headphones level (player_jack_vol). */
#define PLAYER_SET_VOL(v) \
    aout_set_volume_split(player_jack_vol(m, (v)), (aout_is_bt() && bt_hp_abs_vol()) ? 31u : (v), 0x1FFu)
#else
#define PLAYER_BT 0
#define PLAYER_HEALTH(now, ev, hs) do { } while (0)
#define PLAYER_PLAY_STATE(st) do { } while (0)
#define PA_SET(on) audio_pa_set(on)
#define PLAYER_SET_VOL(v) aout_set_volume((v), 0x1FFu)
#endif

/* A headset/unplug or BT disconnect/suspend event that pauses the player in this loop pass also drops a
 * play/pause, speed-dial, jump, or track-change key of the same pass AND disarms any held release-edge key
 * (LEFT/RIGHT or CWX OK) so releasing that pre-unplug press cannot skip tracks, jump, or unpause onto the speaker. */
static void player_drop_resume_key(player_action_t *act, player_keys_t *keys)
{
    if (*act == PLAYER_ACT_PLAY_PAUSE || *act == PLAYER_ACT_SEEK_FWD ||
        *act == PLAYER_ACT_SEEK_BACK || *act == PLAYER_ACT_TRACK_PREV ||
        *act == PLAYER_ACT_TRACK_NEXT || *act == PLAYER_ACT_JUMP_BACK ||
        *act == PLAYER_ACT_JUMP_FWD) {
        *act = PLAYER_ACT_NONE;
    }
    if (keys->held == KEY_LEFT || keys->held == KEY_RIGHT ||
        (keys->has_cwx && keys->held == KEY_ENTER)) {
        keys->ignore = 1u;
    }
}

#define PLAYER_DAC_CHUNK_FRAMES AUDIO_DAC_SLOT_FRAMES
#define PLAYER_MP3_TX_FRAMES     576u
#define PLAYER_M4A_TX_FRAMES     512u
#define PLAYER_FMT_MP3        0x0055u
#define PLAYER_FMT_M4A        0x4D34u

/* CPU0-only, opt-in field diagnostics. Times include preemption: these are the
 * latencies the sinks experience, not exclusive CPU cycles. Never log per frame. */
#if defined(OPENFW_PROFILE_PLAY) && OPENFW_PROFILE_PLAY
static struct {
    uint64_t start, last_write, io_us, dec_us, io_max, dec_max, gap_max, out_us, out_max;
    uint32_t blocks, frames, full, index_reads;
    int speed;
} ph;

static void ph_poll(int speed, const wav_stream_info_t *w)
{
    if (!speed && !ph.start) return;
    uint64_t now = us_timer_now();
    if (ph.start && speed == ph.speed && now - ph.start < 10000000u) return;
    if (ph.start && now - ph.start >= 500000u) {
        openfw_log_puts(w->format_tag == PLAYER_FMT_MP3 ? "PH mp3 " : "PH aac ");
        openfw_log_u32(w->sample_rate);
        openfw_log_putc('/'); openfw_log_u32(w->channels);
        openfw_log_puts(" t="); openfw_log_u32(millis() / 1000u);
        openfw_log_puts(" ms="); openfw_log_u32((uint32_t)((now - ph.start) / 1000u));
        openfw_log_puts(" speed=");
        if (ph.speed < 0) openfw_log_putc('-');
        openfw_log_u32((uint32_t)(ph.speed < 0 ? -ph.speed : ph.speed));
        openfw_log_puts(" pcm="); openfw_log_u32(ph.frames);
        openfw_log_puts(" blk="); openfw_log_u32(ph.blocks);
        openfw_log_puts(" dec_ms="); openfw_log_u32((uint32_t)(ph.dec_us / 1000u));
        openfw_log_puts(" io_ms="); openfw_log_u32((uint32_t)(ph.io_us / 1000u));
        openfw_log_puts(" out_ms="); openfw_log_u32((uint32_t)(ph.out_us / 1000u));
        openfw_log_puts(" idx_rd="); openfw_log_u32(ph.index_reads);
        openfw_log_puts(" full="); openfw_log_u32(ph.full);
        openfw_log_puts(" max_us="); openfw_log_u32((uint32_t)ph.dec_max);
        openfw_log_putc('/'); openfw_log_u32((uint32_t)ph.io_max);
        openfw_log_putc('/'); openfw_log_u32((uint32_t)ph.out_max);
        openfw_log_putc('/'); openfw_log_u32((uint32_t)ph.gap_max);
        openfw_log_putc('\n');
    }
    uint64_t last = ph.start && ph.speed == speed ? ph.last_write : now;
    ph.speed = speed;
    ph.start = speed ? now : 0u;
    ph.last_write = last;
    ph.frames = ph.blocks = ph.full = ph.index_reads = 0;
    ph.out_us = ph.out_max = 0;
    ph.io_us = ph.dec_us = ph.io_max = ph.dec_max = ph.gap_max = 0;
}
#define PH_BEGIN() uint64_t ph_then = ph.start ? us_timer_now() : 0u
#define PH_END(kind) do { if (ph_then) {                         \
    uint64_t dt = us_timer_now() - ph_then;                      \
    ph.kind##_us += dt;                                          \
    if (dt > ph.kind##_max) ph.kind##_max = dt;                  \
} } while (0)
static void ph_write(int n)
{
    if (!ph.start) return;
    if (n <= 0) {
        ph.full++;
        return;
    }
    uint64_t now = us_timer_now(), gap = now - ph.last_write;
    if (gap > ph.gap_max) ph.gap_max = gap;
    ph.last_write = now;
    ph.frames += n;
}
/* A local tap becomes a skip on release. The next file's first accepted
 * samples precede SBC transmission and the headset's presentation delay. */
static void ph_mark(const char *label, uint32_t ms)
{
    openfw_log_puts(label);
    openfw_log_u32(ms);
    openfw_log_putc('\n');
}
#define PH_INDEX_READ() do { if (ph.start) ph.index_reads++; } while (0)
#define PH_BLOCK() do { if (ph.start) ph.blocks++; } while (0)
#else
#define ph_poll(playing, w) ((void)0)
#define ph_write(n) ((void)0)
#define ph_mark(label, ms) ((void)0)
#define PH_BEGIN() ((void)0)
#define PH_END(kind) ((void)0)
#define PH_INDEX_READ() ((void)0)
#define PH_BLOCK() ((void)0)
#endif

/*
 * Main playback buffers:
 *   WAV arm (24 KiB):
 *     g_file_buf : 4096 B raw SD read buffer (used directly for 16-bit PCM)
 *     g_dec_pcm  : 8192 B (4096 samples) IMA-ADPCM decode buffer
 *     g_mono_tx  : 4096 B (1024 stereo frames) mono->stereo / WSOLA staging
 *     g_wired_pcm: 8192 B (4096 samples) jack read-ahead on a stalled headset
 *   MP3 arm (~24.3 KiB in g_openfw_mode_scratch.mp3):
 *     g_mp3_in_buf  : 2048 B sliding MPEG bitstream buffer
 *     g_mp3_dec_pcm : 4608 B (1152 stereo frames) decoded PCM frame buffer
 *     g_mp3_mono_tx : 2304 B (576 stereo frames) mono->stereo / WSOLA staging
 *     g_mp3_dec     : persistent IMDCT/QMF synthesis & bit-reservoir state
 *     g_mp3_scratch : frame decode workspace (kept off the 16 KiB RTOS app stack)
 */
#if (defined(__arm__) && !defined(OPENFW_HOST_MMIO)) || defined(OPENFW_HOST_MODE_SCRATCH)
#define g_file_buf     (g_openfw_mode_scratch.player.file_buf)
#define g_dec_pcm      (g_openfw_mode_scratch.player.dec_pcm)
#define g_mono_tx      (g_openfw_mode_scratch.player.mono_tx)
#define g_wired_pcm    (g_openfw_mode_scratch.player.wired_pcm)
#define g_mp3_in_buf   (g_openfw_mode_scratch.mp3.in_buf)
#define g_mp3_dec_pcm  (g_openfw_mode_scratch.mp3.dec_pcm)
#define g_mp3_mono_tx  (g_openfw_mode_scratch.mp3.mono_tx)
#define g_mp3_recent   (g_openfw_mode_scratch.mp3.recent)
#define g_mp3_anchors  (g_openfw_mode_scratch.mp3.anchors)
#define g_mp3_dec      (g_openfw_mode_scratch.mp3.dec)
#define g_mp3_scratch  (g_openfw_mode_scratch.mp3.scratch)
#define g_m4a_ws       (g_openfw_mode_scratch.m4a)
_Static_assert(sizeof(g_mono_tx) == PLAYER_DAC_CHUNK_FRAMES * 2u * sizeof(int16_t),
               "player scratch mono_tx size mismatch");
_Static_assert(sizeof(g_mp3_mono_tx) == PLAYER_MP3_TX_FRAMES * 2u * sizeof(int16_t),
               "mp3 scratch mono_tx size mismatch");
_Static_assert(sizeof(g_m4a_ws.mid.io.u.mono_tx) == PLAYER_M4A_TX_FRAMES * 2u * sizeof(int16_t),
               "m4a scratch mono_tx size mismatch");
#else
static uint8_t              g_file_buf[4096] __attribute__((aligned(4)));
static int16_t              g_dec_pcm[4096]  __attribute__((aligned(4)));
static int16_t              g_mono_tx[PLAYER_DAC_CHUNK_FRAMES * 2u] __attribute__((aligned(4)));
#if PLAYER_BT
static int16_t              g_wired_pcm[4096] __attribute__((aligned(4)));
#endif
static uint8_t              g_mp3_in_buf[2048] __attribute__((aligned(4)));
static int16_t              g_mp3_dec_pcm[MP3_MAX_SAMPLES_PER_FRAME] __attribute__((aligned(4)));
static int16_t              g_mp3_mono_tx[PLAYER_MP3_TX_FRAMES * 2u] __attribute__((aligned(4)));
static player_mp3_anchor_t  g_mp3_recent[PLAYER_MP3_RECENT_CAP];
static player_mp3_anchor_t  g_mp3_anchors[PLAYER_MP3_ANCHOR_CAP];
static mp3_dec_t            g_mp3_dec;
static mp3_scratch_t        g_mp3_scratch;
static openfw_m4a_scratch_t g_m4a_ws;
#endif

/* 1-sector alignment cache for sequential WAV reads so unaligned data chunks (e.g. data_offset=60
 * in IMA-ADPCM audiobooks) never trigger unaligned SD reads or duplicate tail-sector CMD17s. */
static uint8_t  g_wav_sec_buf[512] __attribute__((aligned(4)));
static uint64_t g_wav_sec_off   = 0ull;
static uint32_t g_wav_sec_valid = 0u;

static int wav_read_aligned_impl(exfat_vol_t *vol, const exfat_entry_t *ent,
                            uint64_t offset, uint8_t *dst, uint32_t len, uint32_t *out_got)
{
    uint32_t total = 0u;
    if (out_got) {
        *out_got = 0u;
    }
    if (!vol || !ent || (!dst && len > 0u) || offset >= ent->size) {
        return -1;
    }
    if ((uint64_t)len > ent->size - offset) {
        len = (uint32_t)(ent->size - offset);
    }

    uint32_t mis = (uint32_t)(offset & 511ull);
    if (mis != 0u) {
        uint64_t sec_off = offset & ~511ull;
        if (!g_wav_sec_valid || g_wav_sec_off != sec_off) {
            uint32_t want = (ent->size - sec_off >= 512ull) ? 512u : (uint32_t)(ent->size - sec_off);
            uint32_t got  = 0u;
            if (exfat_read_file(vol, ent, sec_off, g_wav_sec_buf, want, &got) != 0 || got != want) {
                g_wav_sec_valid = 0u;
                return -1;
            }
            g_wav_sec_off   = sec_off;
            g_wav_sec_valid = got;
        }
        if (mis >= g_wav_sec_valid) {
            return -1;
        }
        uint32_t take = g_wav_sec_valid - mis;
        if (take > len) {
            take = len;
        }
        for (uint32_t i = 0u; i < take; i++) {
            dst[i] = g_wav_sec_buf[mis + i];
        }
        offset += take;
        total  += take;
    }

    uint32_t full = (len - total) & ~511u;
    if (full > 0u) {
        if (((uintptr_t)(dst + total) & 3u) == 0u) {
            uint32_t got = 0u;
            if (exfat_read_file(vol, ent, offset, dst + total, full, &got) != 0 || got != full) {
                g_wav_sec_valid = 0u;
                return -1;
            }
            offset += full;
            total  += full;
        } else {
            while (full > 0u) {
                uint32_t got = 0u;
                if (exfat_read_file(vol, ent, offset, g_wav_sec_buf, 512u, &got) != 0 || got != 512u) {
                    g_wav_sec_valid = 0u;
                    return -1;
                }
                g_wav_sec_off   = offset;
                g_wav_sec_valid = 512u;
                for (uint32_t i = 0u; i < 512u; i++) {
                    dst[total + i] = g_wav_sec_buf[i];
                }
                offset += 512u;
                total  += 512u;
                full   -= 512u;
            }
        }
    }

    uint32_t tail = len - total;
    if (tail > 0u) {
        uint64_t sec_off = offset;
        if (!g_wav_sec_valid || g_wav_sec_off != sec_off) {
            uint32_t want = (ent->size - sec_off >= 512ull) ? 512u : (uint32_t)(ent->size - sec_off);
            uint32_t got  = 0u;
            if (exfat_read_file(vol, ent, sec_off, g_wav_sec_buf, want, &got) != 0 || got != want) {
                g_wav_sec_valid = 0u;
                return -1;
            }
            g_wav_sec_off   = sec_off;
            g_wav_sec_valid = got;
        }
        if (g_wav_sec_valid < tail) {
            return -1;
        }
        for (uint32_t i = 0u; i < tail; i++) {
            dst[total + i] = g_wav_sec_buf[i];
        }
        total += tail;
    }

    if (out_got) {
        *out_got = total;
    }
    return 0;
}

static int wav_read_aligned(exfat_vol_t *vol, const exfat_entry_t *ent,
                            uint64_t offset, uint8_t *dst, uint32_t len, uint32_t *out_got)
{
    PH_BEGIN();
    int rc = wav_read_aligned_impl(vol, ent, offset, dst, len, out_got);
    PH_END(io);
    return rc;
}

/* Retain the continuation of the previous grain for waveform matching. */
#define SCRUB_OVERLAP_MAX 256u
static int16_t        g_scrub_tail[2u * SCRUB_OVERLAP_MAX];
static union {
    cwx_tr_pager_t native;
    cwr_pager_t prepared;
} g_tr_pager;
static int g_prepared;

typedef struct {
    exfat_vol_t   *vol;
    exfat_entry_t *ent;
    uint32_t sector_off;
    uint32_t valid;
} exfat_cwx_io_t;

static int exfat_cwx_read_cb(void *user, uint32_t offset, void *dst, uint32_t len, uint32_t *out_read)
{
    exfat_cwx_io_t *io = (exfat_cwx_io_t *)user;
    if (!io || !io->vol || !io->ent) {
        return -1;
    }
    /* The album browser and the player never run together. Use the same
     * CPU0-only staging area to fetch adjacent sectors in one SD request,
     * including unaligned word-cache fills and compressed lyric rows. */
    uint8_t *sectors = cwr_page(CWR_IO);
    *out_read = 0u;
    while (len > 0u && offset < io->ent->size) {
        if (offset < io->sector_off || offset - io->sector_off >= io->valid) {
            io->sector_off = offset & ~511u;
            if (exfat_read_file(io->vol, io->ent, io->sector_off, sectors, CWR_IO_BYTES,
                                &io->valid) != 0 || !io->valid) {
                io->valid = 0u;
                return -1;
            }
        }
        uint32_t pos = offset - io->sector_off;
        if (pos >= io->valid) return -1;
        uint32_t take = io->valid - pos;
        if (take > len) take = len;
        for (uint32_t i = 0; i < take; i++) {
            ((uint8_t *)dst)[*out_read + i] = sectors[pos + i];
        }
        *out_read += take;
        offset += take;
        len -= take;
    }
    return 0;
}

static void str_copy_cap(char *dst, int cap, const char *src)
{
    int i = 0;
    if (cap <= 0) {
        return;
    }
    while (src && src[i] != '\0' && (i + 1) < cap) {
        dst[i] = src[i];
        i++;
    }
    /* cut at a UTF-8 character boundary (toasts: m->toast_msg is 40 bytes) */
    while (i > 0 && src[i] != '\0' && ((uint8_t)src[i] & 0xC0u) == 0x80u) {
        i--;
    }
    dst[i] = '\0';
}

static void append_str(char *dst, int *pos, int max, const char *s)
{
    while (s && *s != '\0' && *pos < (max - 1)) {
        dst[(*pos)++] = *s++;
    }
}

static void build_path(char *out, int cap, const char *dir_path, const char *name)
{
    int pos = 0;
    if (!dir_path || dir_path[0] == '\0' || (dir_path[0] == '/' && dir_path[1] == '\0')) {
        append_str(out, &pos, cap, "/");
    } else {
        if (dir_path[0] != '/') {
            append_str(out, &pos, cap, "/");
        }
        append_str(out, &pos, cap, dir_path);
        if (pos > 0 && out[pos - 1] != '/') {
            append_str(out, &pos, cap, "/");
        }
    }
    append_str(out, &pos, cap, name);
    out[pos] = '\0';
}

static int make_cwx_path(char *out, int cap, const char *dir_path, const char *wav_name)
{
    char cwx_name[EXFAT_MAX_NAME];
    str_copy_cap(cwx_name, (int)sizeof(cwx_name), wav_name);
    int len = 0;
    while (cwx_name[len] != '\0') {
        len++;
    }
    if (len < 5 || cwx_name[len - 4] != '.') {
        return -1;
    }
    cwx_name[len - 3] = 'c';
    cwx_name[len - 2] = 'w';
    cwx_name[len - 1] = 'x';
    build_path(out, cap, dir_path, cwx_name);
    return 0;
}

static int ascii_eq_ci(const char *a, const char *b)
{
    if (!a || !b) {
        return 0;
    }
    while (*a != '\0' && *b != '\0') {
        char ca = *a++, cb = *b++;
        if (ca >= 'A' && ca <= 'Z') ca = (char)(ca + ('a' - 'A'));
        if (cb >= 'A' && cb <= 'Z') cb = (char)(cb + ('a' - 'A'));
        if (ca != cb) {
            return 0;
        }
    }
    return *a == '\0' && *b == '\0';
}

int player_dir_has_autoplay(exfat_vol_t *vol, const char *dir_path)
{
    if (!vol || !dir_path || dir_path[0] == '\0') {
        return 0;
    }
    /* exFAT lookups compare names ASCII case-insensitively, so ".AUTOPLAY"
     * or ".Autoplay" created on another OS match too. */
    char path[OPENFW_MENU_DIR_CAP + EXFAT_MAX_NAME];
    build_path(path, (int)sizeof(path), dir_path, PLAYER_AUTOPLAY_MARKER);
    exfat_entry_t ent;
    return (exfat_find_path(vol, path, &ent) == 0 && !ent.is_dir) ? 1 : 0;
}

int player_autoplay_next_index(const ui_file_entry_t *files, const char *dirs,
                               unsigned dir_stride, int count, int idx)
{
    if (!files || !dirs || idx < 0 || idx >= count) {
        return -1;
    }
    int next = idx + 1;
    while (next < count && files[next].is_dir) {
        next++;
    }
    if (next >= count) {
        return -1;
    }
    /* Only continue inside the same folder (the root Files view mixes folders) */
    if (!ascii_eq_ci(dirs + (unsigned)idx * dir_stride, dirs + (unsigned)next * dir_stride)) {
        return -1;
    }
    return next;
}

static uint32_t frames_to_ms(uint32_t frames, uint32_t sample_rate)
{
    if (sample_rate == 0u || frames == 0u) {
        return 0u;
    }
    uint64_t ms = ((uint64_t)frames * 1000ull) / (uint64_t)sample_rate;
    return (ms > 0xFFFFFFFFull) ? 0xFFFFFFFFu : (uint32_t)ms;
}

static uint8_t vbat_mv_to_pct(uint32_t mv)
{
    if (mv <= 3400u) return 0u;
    if (mv >= 4180u) return 100u;
    return (uint8_t)(((mv - 3400u) * 100u) / (4180u - 3400u));
}

/* CPU0 storage budget. One optional read needs time for a slow card
 * window plus another decoder block on BT. A checkpoint may write
 * several sectors. Prefer 128 ms in a two-bank ring, then allow a
 * 60 ms write plus 20 ms decode in a single bank. The coordinator
 * enforces the deadline even on a route that never reaches the goal. */
enum {
    PLAYER_READ_DAC_MS = 32u, PLAYER_READ_BT_MS = 64u,
    PLAYER_SAVE_DAC_MS = 64u, PLAYER_SAVE_BT_MS = 128u, PLAYER_SAVE_BT_MIN_MS = 80u,
    PLAYER_SAVE_RELAX_MS = 500u, PLAYER_SAVE_DEADLINE_MS = 1000u
};

static int player_storage_ready(const wav_stream_info_t *w, int checkpoint, uint32_t waited_ms)
{
    uint32_t dac = w->sample_rate * PLAYER_READ_DAC_MS / 1000u;
    uint32_t bt_ms = PLAYER_READ_BT_MS;
    if (checkpoint) {
        uint32_t slot = w->format_tag == PLAYER_FMT_MP3 ? PLAYER_MP3_TX_FRAMES :
                        w->format_tag == PLAYER_FMT_M4A && w->channels == 1u ? PLAYER_M4A_TX_FRAMES :
                        PLAYER_DAC_CHUNK_FRAMES;
        dac = w->sample_rate * PLAYER_SAVE_DAC_MS / 1000u;
        if (dac > 3u * slot) dac = 3u * slot;
        bt_ms = waited_ms < PLAYER_SAVE_RELAX_MS ? PLAYER_SAVE_BT_MS : PLAYER_SAVE_BT_MIN_MS;
    }
    (void)bt_ms; /* BT=0 expands aout_has_read_slack to a DAC-only test */
    return aout_has_read_slack(dac, w->sample_rate * bt_ms / 1000u);
}

static uint32_t populate_transcript_lines(ui_model_t *m, const wav_stream_info_t *w,
                                          uint32_t pos_ms, int paused, int idle, uint32_t previous_sig)
{
    cwx_tr_view_t view;
    cwx_tr_pager_t *pager = &g_tr_pager.native;
    int slack = idle || player_storage_ready(w, 0, 0u);
    int rc = -1;
    if (g_prepared) {
        rc = cwr_update(&g_tr_pager.prepared, pos_ms, paused, slack, &view);
        if (!rc) return previous_sig; /* no new rows to publish while waiting for SD reads */
        if (rc < 0) {
            cwx_stream_t *stream = g_tr_pager.prepared.stream;
            g_prepared = 0;
            cwx_tr_pager_init(pager, stream, CWX_TR_MAX_LINE_W);
            if (!idle) return previous_sig; /* refill audio before trying the native index */
        }
    }
    if (!g_prepared) {
        cwx_tr_io_t io = idle ? CWX_TR_SYNC : slack ? CWX_TR_PACED : CWX_TR_CACHED;
        rc = cwx_tr_pager_poll(pager, pos_ms, paused, io, &view);
        if (rc == CWX_TR_WAIT) return previous_sig;
    }
    m->tr_page = g_prepared ? CWR_PLAYER + 1 : 0;

    for (uint32_t i = 0u; i < CWX_TR_VIEW_LINES; i++) {
        m->tr_lines[i] = view.lines[i];
    }
    m->tr_active_slot   = view.active_slot;
    m->tr_top_line_id   = view.top_line_id;
    m->tr_spoken_len    = view.spoken_len;
    m->tr_word_start    = view.word_start;
    m->tr_word_len      = view.word_len;
    m->tr_speaker       = view.speaker_idx;
    m->tr_speaker_color = view.speaker_color;
    str_copy_cap(m->tr_speaker_name, (int)sizeof(m->tr_speaker_name), view.speaker_name);

    if (rc <= 0) {
        const char *fallback = (pager && pager->cwx && pager->cwx->title[0])
                             ? pager->cwx->title
                             : m->play_file.filename;
        m->tr_lines[1].line_id       = 0;
        m->tr_lines[1].speaker_idx   = 0u;
        m->tr_lines[1].speaker_color = 0u;
        m->tr_lines[1].turn_start    = 1u;
        str_copy_cap(m->tr_lines[1].text, (int)sizeof(m->tr_lines[1].text), fallback);
        uint8_t flen = 0u;
        while (m->tr_lines[1].text[flen] != '\0') flen++;
        m->tr_active_slot = 1;
        m->tr_top_line_id = 0;
        m->tr_spoken_len  = flen;
        m->tr_word_start  = 0u;
        m->tr_word_len    = 0u;
    }

    /* Compact state signature to avoid redundant redraws between word/line transitions */
    uint32_t sig = (uint32_t)m->tr_top_line_id * 16777619u;
    sig ^= (uint32_t)(uint8_t)m->tr_active_slot;  sig *= 16777619u;
    sig ^= (uint32_t)m->tr_spoken_len;            sig *= 16777619u;
    sig ^= (uint32_t)m->tr_word_start << 8;       sig *= 16777619u;
    sig ^= (uint32_t)m->tr_word_len << 16;        sig *= 16777619u;
    if (m->tr_page) {
        for (unsigned i = 0; i < CWX_TR_VIEW_LINES; i++)
            sig = (sig ^ (uint32_t)m->tr_lines[i].line_id) * 16777619u;
    }
    sig ^= (uint32_t)m->tr_speaker << 24;         sig *= 16777619u;
    return sig;
}

void player_keys_init(player_keys_t *s, key_id_t initial, uint32_t now_ms)
{
    s->raw         = initial;
    s->raw_since   = now_ms;
    s->held        = initial;
    s->held_since  = now_ms;
    s->next_repeat = now_ms;
    s->ignore      = (initial != KEY_NONE) ? 1u : 0u;
    s->repeat      = 0u;
    s->track_first = 0u;
    s->has_cwx     = 0u;
    s->hold_fired  = 0u;
    s->dial        = 0u;
}

void player_keys_set_mode(player_keys_t *s, uint8_t track_first, uint8_t has_cwx)
{
    if (!s) {
        return;
    }
    uint8_t tf = track_first ? 1u : 0u;
    uint8_t cw = has_cwx ? 1u : 0u;
    if (s->track_first != tf || s->has_cwx != cw) {
        key_id_t held = s->held;
        uint8_t  dial = s->dial;
        player_keys_init(s, held, s->held_since);
        s->track_first = tf;
        s->has_cwx     = cw;
        s->dial        = dial;
    }
}

void player_keys_set_dial(player_keys_t *s, uint8_t dial)
{
    if (s) {
        s->dial = dial ? 1u : 0u;
    }
}

static void player_keys_resync(player_keys_t *s, key_id_t initial, uint32_t now_ms)
{
    uint8_t tf = s->track_first;
    uint8_t cw = s->has_cwx;
    uint8_t dl = s->dial;
    player_keys_init(s, initial, now_ms);
    s->track_first = tf;
    s->has_cwx     = cw;
    s->dial        = dl;
}

/* Pocket lock (display off): the keys that still act; any other key reads as an unknown one and is ignored. */
static key_id_t pocket_lock_key(key_id_t k)
{
    return (k == KEY_NONE || k == KEY_VOL_UP || k == KEY_VOL_DOWN || k == KEY_ENTER) ? k : KEY_UNKNOWN;
}

static int time_reached(uint32_t now_ms, uint32_t when_ms)
{
    return (int32_t)(now_ms - when_ms) >= 0;
}

static player_action_t seek_action(key_id_t k)
{
    return (k == KEY_RIGHT) ? PLAYER_ACT_SEEK_FWD : PLAYER_ACT_SEEK_BACK;
}

player_action_t player_keys_tick(player_keys_t *s, uint32_t now_ms)
{
    if (s->held == KEY_NONE || s->ignore || !time_reached(now_ms, s->next_repeat)) {
        return PLAYER_ACT_NONE;
    }
    if (s->held == KEY_VOL_UP || s->held == KEY_VOL_DOWN) {
        s->next_repeat = now_ms + PLAYER_KEY_REPEAT_MS;
        return (s->held == KEY_VOL_UP) ? PLAYER_ACT_VOL_UP : PLAYER_ACT_VOL_DOWN;
    }
    if (s->held == KEY_LEFT || s->held == KEY_RIGHT) {
        if (s->track_first) {
            if (!s->hold_fired) {
                s->hold_fired = 1u;
                s->repeat     = 0u;
            } else {
                s->repeat     = 1u;
            }
            s->next_repeat += PLAYER_TRACK_REPEAT_MS;
            if (time_reached(now_ms, s->next_repeat)) s->next_repeat = now_ms + PLAYER_TRACK_REPEAT_MS;
            return seek_action(s->held);
        }
        /* Jump mode. A press at 1x that is still down after PLAYER_TRACK_HOLD_MS enters the dial (hold_fired);
         * a press in the dial stepped it already. Both then step again every PLAYER_KEY_STEP_MS. */
        s->repeat     = s->hold_fired;
        s->hold_fired = 1u;
        s->next_repeat += PLAYER_KEY_STEP_MS;
        if (time_reached(now_ms, s->next_repeat)) s->next_repeat = now_ms + PLAYER_KEY_STEP_MS;
        return seek_action(s->held);
    }
    if (s->held == KEY_ENTER && s->has_cwx && !s->hold_fired) {
        s->hold_fired = 1u;
        return PLAYER_ACT_TOGGLE_CWX;
    }
    return PLAYER_ACT_NONE;
}

player_action_t player_keys_edge(player_keys_t *s, key_id_t key, uint32_t now_ms)
{
    if (key == s->held) {
        return PLAYER_ACT_NONE;
    }

    key_id_t prev_held       = s->held;
    uint8_t  prev_ignore     = s->ignore;
    uint8_t  prev_hold_fired = s->hold_fired;

    player_action_t rel_act = PLAYER_ACT_NONE;
    if (!prev_ignore) {
        if (s->track_first && (prev_held == KEY_LEFT || prev_held == KEY_RIGHT)) {
            rel_act = prev_hold_fired
                    ? PLAYER_ACT_SEEK_STOP
                    : ((prev_held == KEY_RIGHT) ? PLAYER_ACT_TRACK_NEXT : PLAYER_ACT_TRACK_PREV);
        } else if (prev_held == KEY_LEFT || prev_held == KEY_RIGHT) {
            /* jump mode: a tap at 1x jumps on release; after a hold or a dial step the release is silent */
            if (!prev_hold_fired) {
                rel_act = (prev_held == KEY_RIGHT) ? PLAYER_ACT_JUMP_FWD : PLAYER_ACT_JUMP_BACK;
            }
        } else if (s->has_cwx && prev_held == KEY_ENTER && !prev_hold_fired) {
            rel_act = PLAYER_ACT_PLAY_PAUSE;
        }
    }

    s->held       = key;
    s->held_since = now_ms;
    s->ignore     = 0u;
    s->hold_fired = 0u;
    s->repeat     = 0u;

    switch (key) {
    case KEY_NONE:
        return rel_act;
    case KEY_ENTER:
        if (s->has_cwx) {
            s->next_repeat = now_ms + PLAYER_OK_HOLD_MS;
            return rel_act;
        }
        return (rel_act != PLAYER_ACT_NONE) ? rel_act : PLAYER_ACT_PLAY_PAUSE;
    case KEY_BACK:
        return (rel_act != PLAYER_ACT_NONE) ? rel_act : PLAYER_ACT_BACK;
    case KEY_VOL_UP:
    case KEY_VOL_DOWN:
        s->next_repeat = now_ms + PLAYER_KEY_REPEAT_DELAY_MS;
        return (rel_act != PLAYER_ACT_NONE) ? rel_act
             : ((key == KEY_VOL_UP) ? PLAYER_ACT_VOL_UP : PLAYER_ACT_VOL_DOWN);
    case KEY_LEFT:
    case KEY_RIGHT:
        if (s->track_first) {
            s->next_repeat = now_ms + PLAYER_TRACK_HOLD_MS;
            return rel_act;
        }
        if (s->dial) {
            /* in the dial: step on press, as the dial always did */
            s->hold_fired  = 1u;
            s->next_repeat = now_ms + PLAYER_KEY_STEP_MS;
            return (rel_act != PLAYER_ACT_NONE) ? rel_act : seek_action(key);
        }
        /* at 1x: wait for the release (jump) or PLAYER_TRACK_HOLD_MS (into the dial) */
        s->next_repeat = now_ms + PLAYER_TRACK_HOLD_MS;
        return rel_act;
    default:
        s->ignore = 1u;
        return rel_act;
    }
}

player_action_t player_keys_step(player_keys_t *s, key_id_t raw, uint32_t now_ms)
{
    /* Debounce: the resistor ladder passes through other keys' voltage bands
     * while a button moves, so act only on a decode that stayed put. */
    if (raw != s->raw) {
        s->raw       = raw;
        s->raw_since = now_ms;
        return PLAYER_ACT_NONE;
    }
    if (!time_reached(now_ms, s->raw_since + PLAYER_KEY_DEBOUNCE_MS)) {
        return PLAYER_ACT_NONE;
    }

    if (raw == s->held) {
        return player_keys_tick(s, now_ms);
    }
    if (raw != KEY_NONE && s->held != KEY_NONE) {
        player_action_t rel = player_keys_edge(s, KEY_NONE, now_ms);
        if (rel != PLAYER_ACT_NONE) {
            return rel;
        }
    }
    return player_keys_edge(s, raw, now_ms);
}

static uint32_t player_heard_frames(uint32_t played_frames, uint32_t skip_frames)
{
    uint32_t queued = aout_queued_frames();
    uint32_t base   = (played_frames > queued) ? (played_frames - queued) : 0u;
    return base + skip_frames;
}

#define PLAYER_MP3_SYNTH_WARM_FRAMES 2u
#define PLAYER_MP3_EPOCH_CHK_CAP    16u
#define PLAYER_MP3_EPOCH_CHK_STRIDE 32u
#define PLAYER_MP3_EXACT_WALK_BYTES (256u * 1024u)

typedef struct {
    exfat_vol_t         *vol;
    const exfat_entry_t *ent;
    mp3_stream_info_t    info;
    player_mp3_anchor_t  epoch_chk[PLAYER_MP3_EPOCH_CHK_CAP];
    uint32_t             in_len;
    uint32_t             cur_fidx;
    uint32_t             max_indexed_fidx;
    uint32_t             max_indexed_off;
    uint32_t             anchor_stride;
    uint32_t             epoch_origin_fidx;
    uint32_t             epoch_origin_off;
    uint32_t             epoch_true_origin_fidx;
    uint32_t             epoch_last_chk_fidx;
    uint32_t             catchup_fidx;
    uint32_t             catchup_off;
    uint16_t             anchor_cnt;
    uint16_t             recent_cnt;
    uint16_t             recent_wr;
    uint16_t             underflow_run;
    uint16_t             underflow_bytes;
    uint32_t             scrub_off;
    uint32_t             scrub_in_len;
    uint32_t             scrub_cur_fidx;
    uint8_t              epoch_chk_cnt;
    uint8_t              epoch_chk_wr;
    uint8_t              epoch_chk_id;
    uint8_t              scrub_epoch;
    uint8_t              scrub_seq_valid;
    uint8_t              cur_epoch;
    uint8_t              recent_epoch;
    uint8_t              approx_seek_used;
    uint8_t              epoch_eof_id;
    uint8_t              epoch_origin_resolved;
    uint8_t              catchup_valid;
    uint8_t              tail_verified;
    uint8_t              eof;
    uint8_t              io_err;
} player_mp3_rt_t;

typedef struct {
    exfat_vol_t         *vol;
    const exfat_entry_t *ent;
    m4a_stream_info_t    info;
    uint32_t             cur_fidx;
    uint32_t             scrub_cur_fidx;
    uint8_t              bad_frame_run;
    uint8_t              scrub_seq_valid;
    uint8_t              own_ctx_tag;
    uint8_t              last_chap_idx;
    uint8_t              eof;
} player_m4a_rt_t;

static union {
    player_mp3_rt_t mp3;
    player_m4a_rt_t m4a;
} g_codec_rt;
#define g_mp3_rt (g_codec_rt.mp3)
#define g_m4a_rt (g_codec_rt.m4a)

static int player_mp3_probe_read_cb(void *user, uint64_t offset, uint8_t *dst, uint32_t len, uint32_t *out_got)
{
    const player_mp3_rt_t *rt = (const player_mp3_rt_t *)user;
    return wav_read_aligned(rt->vol, rt->ent, offset, dst, len, out_got);
}

static uint32_t player_mp3_max_reserv_bytes(const uint8_t *hdr)
{
    uint32_t layer = 4u - ((hdr[1] >> 1) & 3u);
    if (layer != 3u) {
        return 0u;
    }
    return ((hdr[1] & 0x08u) != 0u) ? 511u : 255u;
}

static uint32_t player_mp3_frame_main_bytes(const uint8_t *hdr, uint32_t flen)
{
    uint32_t layer = 4u - ((hdr[1] >> 1) & 3u);
    uint32_t crc   = ((hdr[1] & 0x01u) == 0u) ? 2u : 0u;
    if (layer != 3u) {
        uint32_t ovh = 4u + crc + 4u;
        return (flen > ovh) ? (flen - ovh) : 0u;
    }
    int mpeg1 = ((hdr[1] & 0x08u) != 0u);
    int mono  = ((hdr[3] & 0xC0u) == 0xC0u);
    uint32_t side = mpeg1 ? (mono ? 17u : 32u) : (mono ? 9u : 17u);
    uint32_t ovh  = 4u + crc + side;
    return (flen > ovh) ? (flen - ovh) : 0u;
}

static uint32_t player_mp3_max_warmup_frames(void)
{
    if (g_mp3_rt.info.layer != 3u) {
        return PLAYER_MP3_SYNTH_WARM_FRAMES + 1u;
    }
    if ((g_mp3_rt.info.mpeg_hdr[1] & 0x08u) != 0u) {
        /* MPEG-1 min Layer-III bitrate (32 kbps @ 48 kHz stereo + CRC) has >= 58 main-data B/frame:
         * ceil(511 / 58) + 2 synthesis frames = 11 frames worst case across all MPEG-1 CBR/VBR files. */
        return 12u;
    }
    /* Always use the conservative MPEG-2/2.5 bound (8 kbps @ 24 kHz stereo + CRC = 1 main-data B/frame -> 257 frames)
     * even when the 64-frame prefix had uniform bitrate, so untagged VBR streams dropping to 8 kbps later never under-warm;
     * player_mp3_trim_warmup() trims actual decoded frames down to ~4 frames on normal bitrates. */
    return 260u;
}

static uint32_t mp3_fidx_net_start(uint32_t fidx)
{
    uint64_t raw  = (uint64_t)fidx * (uint64_t)g_mp3_rt.info.samples_per_frame;
    uint64_t lead = (uint64_t)g_mp3_rt.info.lead_skip;
    if (raw <= lead) {
        return 0u;
    }
    uint64_t net = raw - lead;
    return (net > (uint64_t)MP3_MAX_TOTAL_SAMPLES) ? MP3_MAX_TOTAL_SAMPLES : (uint32_t)net;
}

static uint32_t mp3_eof_exact_total_samples(uint32_t eof_fidx, uint8_t epoch)
{
    uint64_t raw  = (uint64_t)eof_fidx * (uint64_t)g_mp3_rt.info.samples_per_frame;
    uint64_t trim = (uint64_t)g_mp3_rt.info.lead_skip;
    if (epoch == 0u && g_mp3_rt.info.declared_frames > 0u) {
        if (eof_fidx == g_mp3_rt.info.declared_frames) {
            uint64_t full_trim = trim + (uint64_t)g_mp3_rt.info.tail_trim;
            if (raw > full_trim) {
                trim = full_trim;
            }
        } else {
            g_mp3_rt.info.declared_frames = 0u;
            g_mp3_rt.info.tail_trim       = 0u;
        }
    }
    if (raw <= trim) {
        return 0u;
    }
    uint64_t net = raw - trim;
    return (net > (uint64_t)MP3_MAX_TOTAL_SAMPLES) ? MP3_MAX_TOTAL_SAMPLES : (uint32_t)net;
}

static uint32_t mp3_net_to_fidx(uint32_t net_sample)
{
    uint32_t spf = (g_mp3_rt.info.samples_per_frame > 0u) ? (uint32_t)g_mp3_rt.info.samples_per_frame : 1152u;
    uint64_t raw = (uint64_t)net_sample + (uint64_t)g_mp3_rt.info.lead_skip;
    return (uint32_t)(raw / (uint64_t)spf);
}

static void player_mp3_index_init(void)
{
    g_mp3_anchors[0]                = (player_mp3_anchor_t){ 0u, 0u };
    g_mp3_recent[0]                 = (player_mp3_anchor_t){ 0u, 0u };
    g_mp3_rt.in_len                 = 0u;
    g_mp3_rt.cur_fidx               = 0u;
    g_mp3_rt.max_indexed_fidx       = 0u;
    g_mp3_rt.max_indexed_off        = 0u;
    g_mp3_rt.anchor_stride          = 16u;
    g_mp3_rt.epoch_origin_fidx      = 0u;
    g_mp3_rt.epoch_origin_off       = 0u;
    g_mp3_rt.epoch_true_origin_fidx = 0u;
    g_mp3_rt.epoch_last_chk_fidx    = 0u;
    g_mp3_rt.catchup_fidx           = 0u;
    g_mp3_rt.catchup_off            = 0u;
    g_mp3_rt.anchor_cnt             = 1u;
    g_mp3_rt.recent_cnt             = 1u;
    g_mp3_rt.recent_wr              = 1u;
    g_mp3_rt.underflow_run          = 0u;
    g_mp3_rt.underflow_bytes        = 0u;
    g_mp3_rt.scrub_off              = 0u;
    g_mp3_rt.scrub_in_len           = 0u;
    g_mp3_rt.scrub_cur_fidx         = 0u;
    g_mp3_rt.epoch_chk_cnt          = 0u;
    g_mp3_rt.epoch_chk_wr           = 0u;
    g_mp3_rt.epoch_chk_id           = 0u;
    g_mp3_rt.scrub_epoch            = 0u;
    g_mp3_rt.scrub_seq_valid        = 0u;
    g_mp3_rt.cur_epoch              = 0u;
    g_mp3_rt.recent_epoch           = 0u;
    g_mp3_rt.approx_seek_used       = 0u;
    g_mp3_rt.epoch_eof_id           = 0u;
    g_mp3_rt.epoch_origin_resolved  = 0u;
    g_mp3_rt.catchup_valid          = 0u;
    g_mp3_rt.tail_verified          = 0u;
    g_mp3_rt.eof                    = 0u;
    g_mp3_rt.io_err                 = 0u;
}

static void player_mp3_record_anchor_only(uint32_t fidx, uint32_t byte_off)
{
    if (fidx > g_mp3_rt.max_indexed_fidx && byte_off > g_mp3_rt.max_indexed_off) {
        g_mp3_rt.max_indexed_fidx = fidx;
        g_mp3_rt.max_indexed_off  = byte_off;
        uint32_t last_af = g_mp3_anchors[g_mp3_rt.anchor_cnt - 1u].fidx;
        if (fidx >= last_af + g_mp3_rt.anchor_stride) {
            if (g_mp3_rt.anchor_cnt >= PLAYER_MP3_ANCHOR_CAP) {
                for (uint16_t k = 1u; k < PLAYER_MP3_ANCHOR_CAP / 2u; k++) {
                    g_mp3_anchors[k] = g_mp3_anchors[2u * k];
                }
                g_mp3_rt.anchor_cnt    = PLAYER_MP3_ANCHOR_CAP / 2u;
                g_mp3_rt.anchor_stride <<= 1;
            }
            if (fidx >= g_mp3_anchors[g_mp3_rt.anchor_cnt - 1u].fidx + g_mp3_rt.anchor_stride) {
                g_mp3_anchors[g_mp3_rt.anchor_cnt++] = (player_mp3_anchor_t){ fidx, byte_off };
            }
        }
    }
}

static void player_mp3_record_frame(uint32_t fidx, uint32_t byte_off, uint8_t epoch)
{
    if (epoch == 0u) {
        player_mp3_record_anchor_only(fidx, byte_off);
    } else {
        if (g_mp3_rt.epoch_chk_id != epoch) {
            g_mp3_rt.epoch_chk_id        = epoch;
            g_mp3_rt.epoch_chk_cnt       = 1u;
            g_mp3_rt.epoch_chk_wr        = 1u;
            g_mp3_rt.epoch_chk[0]        = (player_mp3_anchor_t){ fidx, byte_off };
            g_mp3_rt.epoch_last_chk_fidx = fidx;
        } else if (fidx >= g_mp3_rt.epoch_last_chk_fidx + PLAYER_MP3_EPOCH_CHK_STRIDE) {
            g_mp3_rt.epoch_chk[g_mp3_rt.epoch_chk_wr] = (player_mp3_anchor_t){ fidx, byte_off };
            g_mp3_rt.epoch_chk_wr = (uint8_t)((g_mp3_rt.epoch_chk_wr + 1u) % PLAYER_MP3_EPOCH_CHK_CAP);
            if (g_mp3_rt.epoch_chk_cnt < PLAYER_MP3_EPOCH_CHK_CAP) {
                g_mp3_rt.epoch_chk_cnt++;
            }
            g_mp3_rt.epoch_last_chk_fidx = fidx;
        }
    }
    if (g_mp3_rt.recent_epoch != epoch) {
        g_mp3_rt.recent_epoch = epoch;
        g_mp3_rt.recent_cnt   = 0u;
        g_mp3_rt.recent_wr    = 0u;
    }
    if (g_mp3_rt.recent_cnt > 0u) {
        uint16_t prev = (uint16_t)((g_mp3_rt.recent_wr + PLAYER_MP3_RECENT_CAP - 1u) % PLAYER_MP3_RECENT_CAP);
        if (g_mp3_recent[prev].fidx == fidx) {
            return;
        }
    }
    g_mp3_recent[g_mp3_rt.recent_wr] = (player_mp3_anchor_t){ fidx, byte_off };
    g_mp3_rt.recent_wr = (uint16_t)((g_mp3_rt.recent_wr + 1u) % PLAYER_MP3_RECENT_CAP);
    if (g_mp3_rt.recent_cnt < PLAYER_MP3_RECENT_CAP) {
        g_mp3_rt.recent_cnt++;
    }
}

/* Verify that every byte in [rel_off .. audio_bytes) is 0x00 (bounded to <= 4096 B).
 * Returns: 1 = verified all-zero tail, 0 = non-zero data follows, -1 = storage I/O error. */
static int player_mp3_is_zero_tail(uint32_t rel_off, const uint8_t *prefix, uint32_t prefix_len)
{
    uint32_t audio_bytes = g_mp3_rt.info.audio_bytes;
    if (rel_off > audio_bytes || audio_bytes - rel_off > 4096u) {
        return 0;
    }
    uint32_t rem = audio_bytes - rel_off;
    if (rem == 0u) {
        return 1;
    }
    uint32_t chk_pre = (prefix_len < rem) ? prefix_len : rem;
    for (uint32_t i = 0u; i < chk_pre; i++) {
        if (prefix[i] != 0u) {
            return 0;
        }
    }
    uint8_t zbuf[64];
    for (uint32_t pos = rel_off + chk_pre; pos < audio_bytes; ) {
        uint32_t want = audio_bytes - pos;
        if (want > (uint32_t)sizeof(zbuf)) {
            want = (uint32_t)sizeof(zbuf);
        }
        uint32_t got = 0u;
        if (wav_read_aligned(g_mp3_rt.vol, g_mp3_rt.ent,
                             (uint64_t)g_mp3_rt.info.audio_offset + (uint64_t)pos,
                             zbuf, want, &got) != 0 || got != want) {
            g_mp3_rt.io_err = 1u;
            return -1;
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

static void mp3_slide_in_buf(uint32_t drop, uint32_t *in_len)
{
    if (drop == 0u) {
        return;
    }
    if (drop >= *in_len) {
        *in_len = 0u;
        return;
    }
    uint32_t rem = *in_len - drop;
    for (uint32_t i = 0u; i < rem; i++) {
        g_mp3_in_buf[i] = g_mp3_in_buf[drop + i];
    }
    *in_len = rem;
}

static int mp3_top_up_buf(exfat_vol_t *vol, const exfat_entry_t *ent,
                          uint32_t data_offset, uint32_t data_bytes,
                          uint32_t *data_off, uint32_t *in_len)
{
    if (*in_len >= (uint32_t)sizeof(g_mp3_in_buf) || *data_off >= data_bytes) {
        return 0;
    }
    uint32_t room = (uint32_t)sizeof(g_mp3_in_buf) - *in_len;
    uint32_t rem  = data_bytes - *data_off;
    uint32_t want = (room < rem) ? room : rem;
    uint32_t got  = 0u;
    if (wav_read_aligned(vol, ent, (uint64_t)data_offset + (uint64_t)(*data_off),
                         g_mp3_in_buf + *in_len, want, &got) != 0 || got == 0u) {
        return -1;
    }
    *data_off += got;
    *in_len   += got;
    return 0;
}

/*
 * Decode next net playable MP3 frame into out_pcm.
 * Returns:
 *   > 0 : net playable PCM frames per channel written to out_pcm
 *     0 : clean EOF (duration_exact limit or physical end / verified all-zero tail)
 *    -1 : storage I/O error
 *    -2 : mid-stream corruption, truncated frame, or incompatible format transition
 */
static int mp3_decode_next(exfat_vol_t *vol, const exfat_entry_t *ent,
                           uint32_t data_offset, uint32_t data_bytes,
                           uint32_t *data_off, uint32_t *in_len,
                           uint32_t *cur_fidx, uint8_t epoch, int16_t *out_pcm)
{
    for (unsigned step = 0u; step < 32u; step++) {
        if (g_mp3_rt.info.duration_exact && epoch == 0u &&
            mp3_fidx_net_start(*cur_fidx) >= g_mp3_rt.info.total_samples) {
            return 0;
        }
        while (*in_len < (uint32_t)sizeof(g_mp3_in_buf) && *data_off < data_bytes) {
            if (mp3_top_up_buf(vol, ent, data_offset, data_bytes, data_off, in_len) < 0) {
                return -1;
            }
        }
        uint32_t frame_byte_off = (*data_off >= *in_len) ? (*data_off - *in_len) : 0u;
        int at_eof = (*data_off >= data_bytes) ? 1 : 0;
        if (*in_len == 0u) {
            return 0;
        }
        if (*in_len < 4u) {
            int zrc = player_mp3_is_zero_tail(frame_byte_off, g_mp3_in_buf, *in_len);
            if (zrc < 0) {
                return -1;
            }
            if (zrc == 0) {
                return -2;
            }
            *in_len = 0u;
            return 0;
        }
        if (g_mp3_in_buf[0] == 0u && g_mp3_in_buf[1] == 0u &&
            g_mp3_in_buf[2] == 0u && g_mp3_in_buf[3] == 0u) {
            int zrc = player_mp3_is_zero_tail(frame_byte_off, g_mp3_in_buf, *in_len);
            if (zrc < 0) {
                return -1;
            }
            if (zrc == 0) {
                return -2;
            }
            *in_len   = 0u;
            *data_off = data_bytes;
            return 0;
        }

        uint32_t cur_main_bytes = 0u;
        if (mp3_hdr_valid_bytes(g_mp3_in_buf)) {
            if (!mp3_hdr_same_format(g_mp3_rt.info.mpeg_hdr, g_mp3_in_buf)) {
                return -2;
            }
            int exp_len = mp3_hdr_frame_total_bytes(g_mp3_in_buf);
            if (exp_len <= 0 || (at_eof && (uint32_t)exp_len > *in_len)) {
                return -2;
            }
            cur_main_bytes = player_mp3_frame_main_bytes(g_mp3_in_buf, (uint32_t)exp_len);
            player_mp3_record_frame(*cur_fidx, frame_byte_off, epoch);
        } else {
            return -2;
        }

        mp3_frame_info_t finfo;
        PH_BEGIN();
        int n = mp3_decode_frame_ex(&g_mp3_dec, &g_mp3_scratch,
                                    g_mp3_in_buf, (int)(*in_len), at_eof, out_pcm, &finfo);
        PH_END(dec);
        PH_BLOCK();
        if (n == 0 && finfo.frame_bytes == 0 && !at_eof) {
            if (*in_len >= (uint32_t)sizeof(g_mp3_in_buf)) {
                return -2;
            }
            continue;
        }
        if (finfo.frame_offset != 0 || finfo.frame_bytes <= 0) {
            return -2;
        }
        mp3_slide_in_buf((uint32_t)finfo.frame_bytes, in_len);

        if (n > 0) {
            if ((uint32_t)finfo.hz != g_mp3_rt.info.sample_rate ||
                (uint16_t)finfo.channels != g_mp3_rt.info.channels ||
                (uint8_t)finfo.layer != g_mp3_rt.info.layer ||
                (uint16_t)n != g_mp3_rt.info.samples_per_frame) {
                return -2;
            }
            g_mp3_rt.underflow_run   = 0u;
            g_mp3_rt.underflow_bytes = 0u;
        } else {
            /* Conceal Layer-III bit-reservoir underflow frames (e.g. stream cut mid-reservoir at byte 0)
             * bounded by the exact MPEG-1/2 reservoir capacity (<= 511 main-data bytes, <= 260 frames). */
            uint32_t max_res = player_mp3_max_reserv_bytes(g_mp3_rt.info.mpeg_hdr);
            if (g_mp3_rt.info.layer == 3u &&
                g_mp3_dec.header[0] == 0xFFu &&
                (uint32_t)finfo.hz == g_mp3_rt.info.sample_rate &&
                (uint16_t)finfo.channels == g_mp3_rt.info.channels &&
                g_mp3_rt.underflow_bytes <= max_res &&
                g_mp3_rt.underflow_run < 260u) {
                uint32_t spf_ch = (uint32_t)g_mp3_rt.info.samples_per_frame *
                                  (uint32_t)g_mp3_rt.info.channels;
                for (uint32_t z = 0u; z < spf_ch; z++) {
                    out_pcm[z] = 0;
                }
                n = (int)g_mp3_rt.info.samples_per_frame;
                g_mp3_rt.underflow_run++;
                uint32_t nb = (uint32_t)g_mp3_rt.underflow_bytes +
                              ((cur_main_bytes > 0u) ? cur_main_bytes : 1u);
                g_mp3_rt.underflow_bytes = (nb > 0xFFFFu) ? 0xFFFFu : (uint16_t)nb;
            } else {
                return -2;
            }
        }

        uint32_t fidx      = (*cur_fidx)++;
        uint64_t raw_start = (uint64_t)fidx * (uint64_t)g_mp3_rt.info.samples_per_frame;
        uint64_t raw_end   = raw_start + (uint64_t)(uint32_t)n;
        uint64_t lead      = (uint64_t)g_mp3_rt.info.lead_skip;
        if (raw_end <= lead) {
            continue;
        }
        uint32_t trim_head = (raw_start < lead) ? (uint32_t)(lead - raw_start) : 0u;
        uint32_t net_count = (uint32_t)n - trim_head;
        if (trim_head > 0u) {
            uint32_t ch = (uint32_t)g_mp3_rt.info.channels;
            for (uint32_t s = 0u; s < net_count * ch; s++) {
                out_pcm[s] = out_pcm[trim_head * ch + s];
            }
        }
        if (!g_mp3_rt.info.duration_exact && epoch == 0u && g_mp3_rt.info.declared_frames > 0u) {
            uint64_t decl_raw = (uint64_t)g_mp3_rt.info.declared_frames * (uint64_t)g_mp3_rt.info.samples_per_frame;
            uint64_t decl_trim = lead + (uint64_t)g_mp3_rt.info.tail_trim;
            uint64_t decl_net  = (decl_raw > decl_trim) ? (decl_raw - decl_trim) : 0ull;
            uint64_t net_start = (raw_start > lead) ? (raw_start - lead) : 0ull;
            if (decl_net > 0ull && net_start + (uint64_t)net_count >= decl_net) {
                /* Verify whether physical EOF actually occurs at declared_frames (<= 12 frames ahead)
                 * before applying LAME gapless tail_trim; if valid frames continue, ignore stale tag. */
                uint32_t wf   = *cur_fidx;
                uint32_t woff = (*data_off >= *in_len) ? (*data_off - *in_len) : 0u;
                int more_frames = 0;
                int hit_phys_end = 0;
                for (unsigned lk = 0u; lk < 16u; lk++) {
                    if (woff >= data_bytes) {
                        hit_phys_end = 1;
                        break;
                    }
                    if (data_bytes - woff < 4u) {
                        if (player_mp3_is_zero_tail(woff, (const uint8_t *)0, 0u) == 1) {
                            hit_phys_end = 1;
                        }
                        break;
                    }
                    uint8_t h4[4];
                    uint32_t g4 = 0u;
                    if (wav_read_aligned(vol, ent, (uint64_t)data_offset + (uint64_t)woff, h4, 4u, &g4) != 0 ||
                        g4 < 4u) {
                        break;
                    }
                    if (h4[0] == 0u && h4[1] == 0u && h4[2] == 0u && h4[3] == 0u) {
                        if (player_mp3_is_zero_tail(woff, h4, 4u) == 1) {
                            hit_phys_end = 1;
                        }
                        break;
                    }
                    if (!mp3_hdr_same_format(g_mp3_rt.info.mpeg_hdr, h4)) {
                        break;
                    }
                    int fl = mp3_hdr_frame_total_bytes(h4);
                    if (fl <= 0 || (uint32_t)fl > data_bytes - woff) {
                        break;
                    }
                    if (wf >= g_mp3_rt.info.declared_frames) {
                        more_frames = 1;
                        break;
                    }
                    woff += (uint32_t)fl;
                    wf++;
                }
                if (!more_frames && hit_phys_end && wf == g_mp3_rt.info.declared_frames) {
                    g_mp3_rt.info.total_samples  = (decl_net > MP3_MAX_TOTAL_SAMPLES)
                                                 ? MP3_MAX_TOTAL_SAMPLES : (uint32_t)decl_net;
                    g_mp3_rt.info.duration_ms    = frames_to_ms(g_mp3_rt.info.total_samples,
                                                                g_mp3_rt.info.sample_rate);
                    g_mp3_rt.info.duration_exact = 1u;
                } else if (more_frames) {
                    g_mp3_rt.info.declared_frames = 0u;
                    g_mp3_rt.info.tail_trim       = 0u;
                }
            }
        }
        if (g_mp3_rt.info.duration_exact && epoch == 0u) {
            uint64_t net_start = (raw_start > lead) ? (raw_start - lead) : 0ull;
            if (net_start >= (uint64_t)g_mp3_rt.info.total_samples) {
                return 0;
            }
            if (net_start + (uint64_t)net_count > (uint64_t)g_mp3_rt.info.total_samples) {
                net_count = g_mp3_rt.info.total_samples - (uint32_t)net_start;
            }
        }
        return (int)net_count;
    }
    return -2;
}

static void player_mp3_sync_duration(wav_stream_info_t *winfo, ui_model_t *m,
                                     uint32_t *dur_ms, uint32_t new_total)
{
    if (new_total == 0u) {
        return;
    }
    if (new_total > MP3_MAX_TOTAL_SAMPLES) {
        new_total = MP3_MAX_TOTAL_SAMPLES;
    }
    uint32_t dms = frames_to_ms(new_total, winfo->sample_rate);
    g_mp3_rt.info.total_samples = new_total;
    g_mp3_rt.info.duration_ms   = dms;
    winfo->total_samples        = new_total;
    winfo->duration_ms          = dms;
    if (dur_ms) {
        *dur_ms = dms;
    }
    if (m) {
        m->play_file.duration_sec   = (dms + 500u) / 1000u;
        m->play_file.duration_known = g_mp3_rt.info.duration_exact;
    }
}

static int player_mp3_walk_headers(uint32_t start_fidx, uint32_t start_off,
                                   uint32_t target_fidx, uint8_t epoch,
                                   uint32_t *out_warm_fidx, uint32_t *out_warm_off,
                                   uint32_t *out_target_off,
                                   uint32_t *out_eof_fidx, uint32_t *out_eof_off);

/* Verify that the physical end of audio_bytes terminates on a valid format-matching frame chain (plus optional
 * <= 4 KiB all-zero padding). Used once when unwalked >4 MiB silent scrubbing reaches the estimated endpoint. */
static int player_mp3_verify_phys_tail(void)
{
    if (g_mp3_rt.tail_verified) {
        return 1;
    }
    uint32_t audio_bytes = g_mp3_rt.info.audio_bytes;
    if (audio_bytes < 24u) {
        return -1;
    }
    g_mp3_rt.scrub_seq_valid = 0u;
    g_mp3_rt.in_len          = 0u;

    uint32_t scan_off = (audio_bytes > 20480u) ? (audio_bytes - 20480u) : 0u;
    uint32_t cand_lim = (audio_bytes - scan_off > 4096u) ? (scan_off + 4096u) : audio_bytes;
    uint32_t win_base = 0u;
    uint32_t win_len  = 0u;

    for (uint32_t cand = scan_off; cand + 4u <= cand_lim; cand++) {
        if (win_len == 0u || cand < win_base ||
            (uint64_t)cand + 4ull > (uint64_t)win_base + (uint64_t)win_len) {
            uint32_t rem  = audio_bytes - cand;
            uint32_t want = (rem > (uint32_t)sizeof(g_mp3_in_buf)) ? (uint32_t)sizeof(g_mp3_in_buf) : rem;
            uint32_t got  = 0u;
            if (wav_read_aligned(g_mp3_rt.vol, g_mp3_rt.ent,
                                 (uint64_t)g_mp3_rt.info.audio_offset + (uint64_t)cand,
                                 g_mp3_in_buf, want, &got) != 0 || got < 4u) {
                return -1;
            }
            win_base = cand;
            win_len  = got;
        }
        const uint8_t *h0 = &g_mp3_in_buf[cand - win_base];
        if (!mp3_hdr_same_format(g_mp3_rt.info.mpeg_hdr, h0)) {
            continue;
        }
        int fl0 = mp3_hdr_frame_total_bytes(h0);
        if (fl0 <= 0 || (uint32_t)fl0 > audio_bytes - cand) {
            continue;
        }
        uint32_t cur     = cand + (uint32_t)fl0;
        uint32_t chained = 1u;
        int      ok      = 0;
        for (;;) {
            if (cur == audio_bytes) {
                ok = 1;
                break;
            }
            if (audio_bytes - cur < 4u) {
                int zrc = player_mp3_is_zero_tail(cur, (const uint8_t *)0, 0u);
                if (zrc < 0) {
                    return -1;
                }
                ok = (zrc == 1) ? 1 : 0;
                break;
            }
            if (cur < win_base || (uint64_t)cur + 4ull > (uint64_t)win_base + (uint64_t)win_len) {
                uint32_t rem  = audio_bytes - cur;
                uint32_t want = (rem > (uint32_t)sizeof(g_mp3_in_buf)) ? (uint32_t)sizeof(g_mp3_in_buf) : rem;
                uint32_t got  = 0u;
                if (wav_read_aligned(g_mp3_rt.vol, g_mp3_rt.ent,
                                     (uint64_t)g_mp3_rt.info.audio_offset + (uint64_t)cur,
                                     g_mp3_in_buf, want, &got) != 0 || got < 4u) {
                    return -1;
                }
                win_base = cur;
                win_len  = got;
            }
            const uint8_t *fh = &g_mp3_in_buf[cur - win_base];
            uint32_t avail    = win_len - (cur - win_base);
            if (fh[0] == 0u && fh[1] == 0u && fh[2] == 0u && fh[3] == 0u) {
                int zrc = player_mp3_is_zero_tail(cur, fh, avail);
                if (zrc < 0) {
                    return -1;
                }
                ok = (zrc == 1) ? 1 : 0;
                break;
            }
            if (!mp3_hdr_same_format(g_mp3_rt.info.mpeg_hdr, fh)) {
                break;
            }
            int flen = mp3_hdr_frame_total_bytes(fh);
            if (flen <= 0 || (uint32_t)flen > audio_bytes - cur) {
                break;
            }
            cur += (uint32_t)flen;
            chained++;
        }
        if (ok && (scan_off == 0u || chained >= 3u)) {
            g_mp3_rt.tail_verified = 1u;
            return 1;
        }
    }
    return -1;
}

/* Resolve whether an approximate (!duration_exact) MP3 stream continues past want_sample.
 * Returns: 1 = stream continues (winfo->total_samples > want_sample), 0 = verified physical EOF, -1 = I/O or format error. */
static int player_mp3_extend_est_if_needed(wav_stream_info_t *winfo, ui_model_t *m,
                                           uint32_t *dur_ms, uint64_t want_sample,
                                           int allow_large_est)
{
    if (winfo->format_tag != PLAYER_FMT_MP3) {
        return (want_sample < (uint64_t)winfo->total_samples) ? 1 : 0;
    }
    if (want_sample >= (uint64_t)MP3_MAX_TOTAL_SAMPLES) {
        want_sample = (uint64_t)MP3_MAX_TOTAL_SAMPLES - 1ull;
    }
    if (g_mp3_rt.info.duration_exact ||
        (g_mp3_rt.epoch_eof_id != 0u && g_mp3_rt.epoch_eof_id == g_mp3_rt.cur_epoch)) {
        return (want_sample < (uint64_t)winfo->total_samples) ? 1 : 0;
    }

    uint32_t anchor_fidx = 0u;
    uint32_t anchor_off  = 0u;
    if (g_mp3_rt.cur_epoch == 0u) {
        anchor_fidx = g_mp3_anchors[g_mp3_rt.anchor_cnt - 1u].fidx;
        anchor_off  = g_mp3_anchors[g_mp3_rt.anchor_cnt - 1u].byte_off;
        if (g_mp3_rt.recent_epoch == 0u) {
            for (uint16_t r = 0u; r < g_mp3_rt.recent_cnt; r++) {
                if (g_mp3_recent[r].fidx > anchor_fidx) {
                    anchor_fidx = g_mp3_recent[r].fidx;
                    anchor_off  = g_mp3_recent[r].byte_off;
                }
            }
        }
    } else {
        anchor_fidx = g_mp3_rt.epoch_origin_fidx;
        anchor_off  = g_mp3_rt.epoch_origin_off;
        if (g_mp3_rt.epoch_chk_id == g_mp3_rt.cur_epoch) {
            for (uint8_t c = 0u; c < g_mp3_rt.epoch_chk_cnt; c++) {
                if (g_mp3_rt.epoch_chk[c].fidx > anchor_fidx) {
                    anchor_fidx = g_mp3_rt.epoch_chk[c].fidx;
                    anchor_off  = g_mp3_rt.epoch_chk[c].byte_off;
                }
            }
        }
        if (g_mp3_rt.recent_epoch == g_mp3_rt.cur_epoch) {
            for (uint16_t r = 0u; r < g_mp3_rt.recent_cnt; r++) {
                if (g_mp3_recent[r].fidx > anchor_fidx) {
                    anchor_fidx = g_mp3_recent[r].fidx;
                    anchor_off  = g_mp3_recent[r].byte_off;
                }
            }
        }
    }

    uint32_t want_fidx = mp3_net_to_fidx((uint32_t)want_sample) + 1u;
    if (want_fidx >= anchor_fidx &&
        (allow_large_est ||
         (want_fidx - anchor_fidx) <= 4096u ||
         (uint64_t)winfo->data_bytes - (uint64_t)anchor_off <= 4ull * 1024ull * 1024ull)) {
        /* Batch header walks in >= 512-frame (~12-18 s) verified chunks so 2x/4x sequential scrubbing does not
         * re-walk and re-seek on every 31 ms WSOLA grain. Startup bookmark recovery (allow_large_est) also walks
         * exact frame progression from anchor_fidx so bookmarks land at their true physical frame rather than near EOF. */
        uint32_t walk_fidx = ((want_fidx - anchor_fidx) < 512u) ? (anchor_fidx + 512u) : want_fidx;
        uint32_t dwf = 0u, dwo = 0u, dt = 0u, eof_fidx = 0u, eof_off = 0u;
        int wrc = player_mp3_walk_headers(anchor_fidx, anchor_off, walk_fidx, g_mp3_rt.cur_epoch,
                                          &dwf, &dwo, &dt, &eof_fidx, &eof_off);
        if (wrc < 0) {
            return -1;
        }
        if (wrc > 0) {
            uint32_t min_tot = mp3_fidx_net_start(walk_fidx + 1u);
            if (g_mp3_rt.cur_epoch == 0u && g_mp3_rt.info.declared_frames == 0u &&
                dt > 0u && dt < winfo->data_bytes) {
                uint64_t scaled_fidx = ((uint64_t)walk_fidx * (uint64_t)winfo->data_bytes) / (uint64_t)dt;
                if (scaled_fidx > (uint64_t)(walk_fidx + 1u)) {
                    uint32_t spf   = (g_mp3_rt.info.samples_per_frame > 0u) ? (uint32_t)g_mp3_rt.info.samples_per_frame : 1152u;
                    uint32_t max_f = MP3_MAX_TOTAL_SAMPLES / spf;
                    uint32_t sf    = (scaled_fidx > (uint64_t)max_f) ? max_f : (uint32_t)scaled_fidx;
                    uint32_t stot  = mp3_fidx_net_start(sf);
                    if (stot > min_tot) {
                        min_tot = stot;
                    }
                }
            }
            if (min_tot > winfo->total_samples) {
                player_mp3_sync_duration(winfo, m, dur_ms, min_tot);
            }
            return 1;
        }
        if (eof_fidx == 0u) {
            return -1;
        }
        uint32_t true_eof_samples = mp3_eof_exact_total_samples(eof_fidx, g_mp3_rt.cur_epoch);
        if (g_mp3_rt.cur_epoch == 0u) {
            g_mp3_rt.info.duration_exact = 1u;
        } else {
            g_mp3_rt.epoch_eof_id = g_mp3_rt.cur_epoch;
        }
        player_mp3_sync_duration(winfo, m, dur_ms, true_eof_samples);
        return (want_sample < (uint64_t)winfo->total_samples) ? 1 : 0;
    }

    /* Unwalked >4 MiB silent-scrub jump: mp3_seek_byte_offset already maps winfo->total_samples to 100% of
     * audio_bytes, so do not extend total_samples; verify once that the physical tail closes cleanly. */
    if (player_mp3_verify_phys_tail() < 0) {
        return -1;
    }
    return (want_sample < (uint64_t)winfo->total_samples) ? 1 : 0;
}

/* Trim warmup start forward from (start_fidx, start_off) -> (target_fidx, target_off) so we decode
 * only the minimal suffix needed to supply >= max_reserv main-data bytes BEFORE 2 synthesis-warmup frames. */
static int player_mp3_trim_warmup(uint32_t start_fidx, uint32_t start_off,
                                  uint32_t target_fidx, uint32_t total_main_bytes,
                                  uint32_t last2_main_bytes,
                                  uint32_t *out_warm_fidx, uint32_t *out_warm_off)
{
    uint32_t walked      = target_fidx - start_fidx;
    uint32_t need_reserv = player_mp3_max_reserv_bytes(g_mp3_rt.info.mpeg_hdr);
    uint32_t reserv_pool = (total_main_bytes > last2_main_bytes) ? (total_main_bytes - last2_main_bytes) : 0u;
    if (walked <= PLAYER_MP3_SYNTH_WARM_FRAMES + 1u || reserv_pool <= need_reserv) {
        *out_warm_fidx = start_fidx;
        *out_warm_off  = start_off;
        return 0;
    }

    uint32_t wf          = start_fidx;
    uint32_t woff        = start_off;
    uint32_t audio_bytes = g_mp3_rt.info.audio_bytes;
    uint32_t win_base    = 0u;
    uint32_t win_len     = 0u;

    while (target_fidx - wf > PLAYER_MP3_SYNTH_WARM_FRAMES + 1u) {
        if (woff >= audio_bytes || audio_bytes - woff < 4u) {
            break;
        }
        if (win_len == 0u || woff < win_base || (uint64_t)woff + 8ull > (uint64_t)win_base + (uint64_t)win_len) {
            uint32_t rem  = audio_bytes - woff;
            uint32_t want = (rem > (uint32_t)sizeof(g_mp3_in_buf)) ? (uint32_t)sizeof(g_mp3_in_buf) : rem;
            uint32_t got  = 0u;
            if (wav_read_aligned(g_mp3_rt.vol, g_mp3_rt.ent,
                                 (uint64_t)g_mp3_rt.info.audio_offset + (uint64_t)woff,
                                 g_mp3_in_buf, want, &got) != 0 || got < 4u) {
                return -1;
            }
            win_base = woff;
            win_len  = got;
        }
        const uint8_t *fh = &g_mp3_in_buf[woff - win_base];
        int flen = mp3_hdr_frame_total_bytes(fh);
        if (flen <= 0 || (uint32_t)flen > audio_bytes - woff) {
            break;
        }
        uint32_t fmain = player_mp3_frame_main_bytes(fh, (uint32_t)flen);
        if (reserv_pool < need_reserv + fmain) {
            break;
        }
        reserv_pool -= fmain;
        woff        += (uint32_t)flen;
        wf++;
    }

    *out_warm_fidx = wf;
    *out_warm_off  = woff;
    return 0;
}

/* Walk 4-byte headers from (start_fidx, start_off) to target_fidx within a single epoch, selecting exact
 * reservoir + synthesis warmup. Returns: 1 = reached target_fidx, 0 = hit clean physical EOF early, -1 = error. */
static int player_mp3_walk_headers(uint32_t start_fidx, uint32_t start_off,
                                   uint32_t target_fidx, uint8_t epoch,
                                   uint32_t *out_warm_fidx, uint32_t *out_warm_off,
                                   uint32_t *out_target_off,
                                   uint32_t *out_eof_fidx, uint32_t *out_eof_off)
{
    uint32_t cur_fidx    = start_fidx;
    uint32_t cur_off     = start_off;
    uint32_t audio_bytes = g_mp3_rt.info.audio_bytes;
    uint32_t win_base    = 0u;
    uint32_t win_len     = 0u;
    uint32_t total_main  = 0u;
    uint32_t prev1_main  = 0u;
    uint32_t prev2_main  = 0u;

    while (cur_fidx < target_fidx) {
        if ((cur_fidx & 255u) == 0u) {
            wdt_feed();
        }
        player_mp3_record_frame(cur_fidx, cur_off, epoch);
        if (cur_off >= audio_bytes) {
            *out_eof_fidx = cur_fidx;
            *out_eof_off  = cur_off;
            return 0;
        }
        if (audio_bytes - cur_off < 4u) {
            int zrc = player_mp3_is_zero_tail(cur_off, (const uint8_t *)0, 0u);
            if (zrc <= 0) {
                return -1;
            }
            *out_eof_fidx = cur_fidx;
            *out_eof_off  = cur_off;
            return 0;
        }
        if (win_len == 0u || cur_off < win_base ||
            (uint64_t)cur_off + 8ull > (uint64_t)win_base + (uint64_t)win_len) {
            uint32_t rem  = audio_bytes - cur_off;
            uint32_t want = (rem > (uint32_t)sizeof(g_mp3_in_buf)) ? (uint32_t)sizeof(g_mp3_in_buf) : rem;
            uint32_t got  = 0u;
            g_mp3_rt.scrub_seq_valid = 0u;
            g_mp3_rt.in_len          = 0u;
            if (wav_read_aligned(g_mp3_rt.vol, g_mp3_rt.ent,
                                 (uint64_t)g_mp3_rt.info.audio_offset + (uint64_t)cur_off,
                                 g_mp3_in_buf, want, &got) != 0 || got < 4u) {
                return -1;
            }
            win_base = cur_off;
            win_len  = got;
        }
        const uint8_t *fh = &g_mp3_in_buf[cur_off - win_base];
        uint32_t avail    = win_len - (cur_off - win_base);
        if (fh[0] == 0u && fh[1] == 0u && fh[2] == 0u && fh[3] == 0u) {
            int zrc = player_mp3_is_zero_tail(cur_off, fh, avail);
            if (zrc <= 0) {
                return -1;
            }
            *out_eof_fidx = cur_fidx;
            *out_eof_off  = cur_off;
            return 0;
        }
        if (!mp3_hdr_same_format(g_mp3_rt.info.mpeg_hdr, fh)) {
            return -1;
        }
        int flen = mp3_hdr_frame_total_bytes(fh);
        if (flen <= 0 || (uint32_t)flen > audio_bytes - cur_off) {
            return -1;
        }
        uint32_t fmain = player_mp3_frame_main_bytes(fh, (uint32_t)flen);
        total_main += fmain;
        prev2_main  = prev1_main;
        prev1_main  = fmain;
        cur_off    += (uint32_t)flen;
        cur_fidx++;
    }

    player_mp3_record_frame(cur_fidx, cur_off, epoch);
    if (player_mp3_trim_warmup(start_fidx, start_off, target_fidx,
                               total_main, prev1_main + prev2_main,
                               out_warm_fidx, out_warm_off) < 0) {
        return -1;
    }
    *out_target_off = cur_off;
    return 1;
}

/* Locate a chain of >= 3 consecutive format-matching frame headers starting in [scan_off .. search_lim).
 * Returns physical byte offset >= scan_off on success, UINT32_MAX if no chain is found, or -1 on I/O error. */
static int64_t player_mp3_find_sync(uint32_t scan_off, uint32_t limit_off)
{
    uint32_t audio_bytes = g_mp3_rt.info.audio_bytes;
    if (limit_off > audio_bytes) {
        limit_off = audio_bytes;
    }
    uint32_t search_lim = (limit_off - scan_off > 8192u) ? (scan_off + 8192u) : limit_off;
    for (uint32_t woff = scan_off; woff <= search_lim && search_lim - woff >= 4u; ) {
        uint32_t rem  = audio_bytes - woff;
        uint32_t want = (rem > (uint32_t)sizeof(g_mp3_in_buf)) ? (uint32_t)sizeof(g_mp3_in_buf) : rem;
        uint32_t got  = 0u;
        if (wav_read_aligned(g_mp3_rt.vol, g_mp3_rt.ent,
                             (uint64_t)g_mp3_rt.info.audio_offset + (uint64_t)woff,
                             g_mp3_in_buf, want, &got) != 0 || got < 4u) {
            return -1;
        }
        for (uint32_t i = 0u; i + 4u <= got && woff + i + 4u <= search_lim; i++) {
            const uint8_t *h0 = &g_mp3_in_buf[i];
            if (!mp3_hdr_same_format(g_mp3_rt.info.mpeg_hdr, h0)) {
                continue;
            }
            int f0 = mp3_hdr_frame_total_bytes(h0);
            uint32_t pos0 = woff + i;
            if (f0 <= 0 || (uint32_t)f0 > audio_bytes - pos0) {
                continue;
            }
            /* Verify 2 more chained headers via direct 4-byte reads if outside current window */
            uint32_t p1 = pos0 + (uint32_t)f0;
            if (p1 == audio_bytes) {
                return (int64_t)pos0;
            }
            if (audio_bytes - p1 < 4u) {
                continue;
            }
            uint8_t h1[4];
            uint32_t g1 = 0u;
            if ((uint64_t)(p1 - woff) + 4ull <= (uint64_t)got) {
                for (unsigned b = 0u; b < 4u; b++) h1[b] = g_mp3_in_buf[p1 - woff + b];
                g1 = 4u;
            } else if (wav_read_aligned(g_mp3_rt.vol, g_mp3_rt.ent,
                                        (uint64_t)g_mp3_rt.info.audio_offset + (uint64_t)p1,
                                        h1, 4u, &g1) != 0) {
                return -1;
            }
            if (g1 < 4u || !mp3_hdr_same_format(g_mp3_rt.info.mpeg_hdr, h1)) {
                continue;
            }
            int f1 = mp3_hdr_frame_total_bytes(h1);
            if (f1 <= 0 || (uint32_t)f1 > audio_bytes - p1) {
                continue;
            }
            uint32_t p2 = p1 + (uint32_t)f1;
            if (p2 == audio_bytes) {
                return (int64_t)pos0;
            }
            if (audio_bytes - p2 >= 4u) {
                uint8_t h2[4];
                uint32_t g2 = 0u;
                if ((uint64_t)(p2 - woff) + 4ull <= (uint64_t)got) {
                    for (unsigned b = 0u; b < 4u; b++) h2[b] = g_mp3_in_buf[p2 - woff + b];
                    g2 = 4u;
                } else if (wav_read_aligned(g_mp3_rt.vol, g_mp3_rt.ent,
                                            (uint64_t)g_mp3_rt.info.audio_offset + (uint64_t)p2,
                                            h2, 4u, &g2) != 0) {
                    return -1;
                }
                if (g2 == 4u && (mp3_hdr_same_format(g_mp3_rt.info.mpeg_hdr, h2) ||
                                 (h2[0] == 0u && h2[1] == 0u && h2[2] == 0u && h2[3] == 0u &&
                                  player_mp3_is_zero_tail(p2, h2, 4u) == 1))) {
                    return (int64_t)pos0;
                }
            }
        }
        if (got <= 4u || got >= search_lim - woff) {
            break;
        }
        woff += got - 3u;
    }
    return (int64_t)UINT32_MAX;
}

/* Extend an active coarse epoch's origin backward by verified physical frame chains ending at
 * epoch_origin_off so -10s jumps and -2x/-4x reverse WSOLA scrubs never consult quantized TOC buckets
 * or average-bitrate VBR estimates that could snap forward into an audio loop.
 * Returns 0 (best-effort extension applied) or -1 on storage I/O error. */
static int player_mp3_extend_epoch_back(uint32_t pre_fidx)
{
    uint32_t audio_bytes = g_mp3_rt.info.audio_bytes;
    uint32_t orig_fidx   = g_mp3_rt.epoch_origin_fidx;
    uint32_t orig_off    = g_mp3_rt.epoch_origin_off;
    if (orig_fidx <= pre_fidx || orig_off == 0u) {
        return 0;
    }
    uint32_t need_frames = orig_fidx - pre_fidx;
    uint32_t back = 65536u;
    if (need_frames > 128u) {
        uint64_t est_b = (uint64_t)need_frames * 512ull;
        if (est_b > (uint64_t)back) {
            back = (est_b > 262144ull) ? 262144u : (uint32_t)est_b;
        }
    }
    for (unsigned attempt = 0u; attempt < 5u && orig_fidx > pre_fidx && orig_off > 0u; attempt++) {
        uint32_t scan_off = (orig_off > back) ? (orig_off - back) : 0u;
        int64_t  s_res    = player_mp3_find_sync(scan_off, orig_off);
        if (s_res < 0) {
            return -1;
        }
        if ((uint64_t)s_res >= (uint64_t)orig_off) {
            break;
        }
        uint32_t sync_off = (uint32_t)s_res;
        uint32_t cur      = sync_off;
        uint32_t n_back   = 0u;
        uint32_t win_base = 0u;
        uint32_t win_len  = 0u;
        while (cur < orig_off && audio_bytes - cur >= 4u) {
            if ((n_back & 255u) == 0u) {
                wdt_feed();
            }
            if (win_len == 0u || cur < win_base ||
                (uint64_t)cur + 8ull > (uint64_t)win_base + (uint64_t)win_len) {
                uint32_t rem  = audio_bytes - cur;
                uint32_t want = (rem > (uint32_t)sizeof(g_mp3_in_buf)) ? (uint32_t)sizeof(g_mp3_in_buf) : rem;
                uint32_t got  = 0u;
                if (wav_read_aligned(g_mp3_rt.vol, g_mp3_rt.ent,
                                     (uint64_t)g_mp3_rt.info.audio_offset + (uint64_t)cur,
                                     g_mp3_in_buf, want, &got) != 0 || got < 4u) {
                    return -1;
                }
                win_base = cur;
                win_len  = got;
            }
            const uint8_t *fh = &g_mp3_in_buf[cur - win_base];
            if (!mp3_hdr_same_format(g_mp3_rt.info.mpeg_hdr, fh)) {
                break;
            }
            int flen = mp3_hdr_frame_total_bytes(fh);
            if (flen <= 0 || (uint32_t)flen > orig_off - cur) {
                break;
            }
            cur += (uint32_t)flen;
            n_back++;
        }
        if (cur != orig_off || n_back == 0u) {
            break;
        }
        if (n_back > orig_fidx) {
            uint32_t drop = n_back - orig_fidx;
            win_base = 0u;
            win_len  = 0u;
            while (drop > 0u && sync_off < orig_off) {
                if (win_len == 0u || sync_off < win_base ||
                    (uint64_t)sync_off + 8ull > (uint64_t)win_base + (uint64_t)win_len) {
                    uint32_t rem  = audio_bytes - sync_off;
                    uint32_t want = (rem > (uint32_t)sizeof(g_mp3_in_buf)) ? (uint32_t)sizeof(g_mp3_in_buf) : rem;
                    uint32_t got  = 0u;
                    if (wav_read_aligned(g_mp3_rt.vol, g_mp3_rt.ent,
                                         (uint64_t)g_mp3_rt.info.audio_offset + (uint64_t)sync_off,
                                         g_mp3_in_buf, want, &got) != 0 || got < 4u) {
                        return -1;
                    }
                    win_base = sync_off;
                    win_len  = got;
                }
                const uint8_t *fh = &g_mp3_in_buf[sync_off - win_base];
                int flen = mp3_hdr_frame_total_bytes(fh);
                if (flen <= 0 || (uint32_t)flen > orig_off - sync_off) {
                    return -1;
                }
                sync_off += (uint32_t)flen;
                n_back--;
                drop--;
            }
        }
        orig_fidx -= n_back;
        orig_off   = sync_off;
        g_mp3_rt.epoch_origin_fidx     = orig_fidx;
        g_mp3_rt.epoch_origin_off      = orig_off;
        g_mp3_rt.epoch_origin_resolved = 0u;
        player_mp3_record_frame(orig_fidx, orig_off, g_mp3_rt.cur_epoch);
        if (scan_off == 0u) {
            break;
        }
        if (back < 524288u) {
            back <<= 1;
        }
    }
    return 0;
}

/* Coarse resync + dynamic reservoir/synthesis warmup discovery for unindexed >256 KiB jumps in large files. */
static int player_mp3_coarse_locate(uint32_t est_off, uint32_t target_fidx,
                                    uint32_t *out_warm_fidx, uint32_t *out_warm_off,
                                    uint32_t *out_target_off)
{
    uint32_t audio_bytes = g_mp3_rt.info.audio_bytes;
    if (est_off >= audio_bytes) {
        est_off = (audio_bytes > 0u) ? (audio_bytes - 1u) : 0u;
    }
    uint32_t back     = 24576u;
    uint32_t scan_off = (est_off > back) ? (est_off - back) : 0u;
    int64_t  s_res    = player_mp3_find_sync(scan_off, audio_bytes);
    if (s_res < 0 || (uint64_t)s_res >= (uint64_t)UINT32_MAX) {
        return -1;
    }
    uint32_t sync_off = (uint32_t)s_res;

    /* 2. Walk verified frame headers forward from sync_off up to est_off, measuring main-data reservoir pool */
    uint32_t cur        = sync_off;
    uint32_t n_walked   = 0u;
    uint32_t total_main = 0u;
    uint32_t prev1_main = 0u;
    uint32_t prev2_main = 0u;
    uint32_t win_base   = 0u;
    uint32_t win_len    = 0u;

    while (cur < audio_bytes && cur < est_off && audio_bytes - cur >= 4u) {
        if (win_len == 0u || cur < win_base ||
            (uint64_t)cur + 8ull > (uint64_t)win_base + (uint64_t)win_len) {
            uint32_t rem  = audio_bytes - cur;
            uint32_t want = (rem > (uint32_t)sizeof(g_mp3_in_buf)) ? (uint32_t)sizeof(g_mp3_in_buf) : rem;
            uint32_t got  = 0u;
            if (wav_read_aligned(g_mp3_rt.vol, g_mp3_rt.ent,
                                 (uint64_t)g_mp3_rt.info.audio_offset + (uint64_t)cur,
                                 g_mp3_in_buf, want, &got) != 0 || got < 4u) {
                return -1;
            }
            win_base = cur;
            win_len  = got;
        }
        const uint8_t *fh = &g_mp3_in_buf[cur - win_base];
        if (!mp3_hdr_same_format(g_mp3_rt.info.mpeg_hdr, fh)) {
            break;
        }
        int flen = mp3_hdr_frame_total_bytes(fh);
        if (flen <= 0 || (uint32_t)flen > audio_bytes - cur || (uint32_t)flen > est_off - cur) {
            break;
        }
        uint32_t fmain = player_mp3_frame_main_bytes(fh, (uint32_t)flen);
        total_main += fmain;
        prev2_main  = prev1_main;
        prev1_main  = fmain;
        cur        += (uint32_t)flen;
        n_walked++;
    }

    uint32_t target_off = cur;
    if (n_walked > target_fidx) {
        /* Advance sync_off so nominal frame index never underflows 0 */
        uint32_t drop = n_walked - target_fidx;
        win_base = 0u;
        win_len  = 0u;
        while (drop > 0u && sync_off < target_off) {
            if (win_len == 0u || sync_off < win_base ||
                (uint64_t)sync_off + 8ull > (uint64_t)win_base + (uint64_t)win_len) {
                uint32_t rem  = audio_bytes - sync_off;
                uint32_t want = (rem > (uint32_t)sizeof(g_mp3_in_buf)) ? (uint32_t)sizeof(g_mp3_in_buf) : rem;
                uint32_t got  = 0u;
                if (wav_read_aligned(g_mp3_rt.vol, g_mp3_rt.ent,
                                     (uint64_t)g_mp3_rt.info.audio_offset + (uint64_t)sync_off,
                                     g_mp3_in_buf, want, &got) != 0 || got < 4u) {
                    return -1;
                }
                win_base = sync_off;
                win_len  = got;
            }
            const uint8_t *fh = &g_mp3_in_buf[sync_off - win_base];
            int flen = mp3_hdr_frame_total_bytes(fh);
            if (flen <= 0 || (uint32_t)flen > target_off - sync_off) {
                return -1;
            }
            uint32_t fmain = player_mp3_frame_main_bytes(fh, (uint32_t)flen);
            total_main = (total_main > fmain) ? (total_main - fmain) : 0u;
            sync_off  += (uint32_t)flen;
            n_walked--;
            drop--;
        }
    }

    uint32_t sync_fidx = target_fidx - n_walked;
    uint32_t wf        = sync_fidx;
    uint32_t woff      = sync_off;
    if (player_mp3_trim_warmup(sync_fidx, sync_off, target_fidx,
                               total_main, prev1_main + prev2_main,
                               &wf, &woff) < 0) {
        return -1;
    }

    g_mp3_rt.approx_seek_used = 1u;
    g_mp3_rt.cur_epoch++;
    if (g_mp3_rt.cur_epoch == 0u) {
        g_mp3_rt.cur_epoch = 1u;
    }
    g_mp3_rt.epoch_eof_id          = 0u;
    g_mp3_rt.epoch_true_origin_fidx = 0u;
    g_mp3_rt.epoch_origin_resolved  = 0u;
    /* Anchor epoch origin at un-trimmed sync_fidx/sync_off (up to 24 KiB earlier) so a pause or reroute
     * immediately after the seek retains the active epoch and still has full reservoir + synthesis preroll. */
    g_mp3_rt.epoch_origin_fidx = sync_fidx;
    g_mp3_rt.epoch_origin_off  = sync_off;
    player_mp3_record_frame(sync_fidx, sync_off, g_mp3_rt.cur_epoch);
    if (wf > sync_fidx) {
        player_mp3_record_frame(wf, woff, g_mp3_rt.cur_epoch);
    }

    *out_warm_fidx  = wf;
    *out_warm_off   = woff;
    *out_target_off = target_off;
    return 0;
}

static int player_mp3_seek(uint32_t target, uint32_t *data_off, uint32_t *played_frames)
{
    g_mp3_rt.eof             = 0u;
    g_mp3_rt.io_err          = 0u;
    g_mp3_rt.scrub_seq_valid = 0u;

    if (g_mp3_rt.info.audio_bytes == 0u) {
        mp3_dec_init(&g_mp3_dec);
        g_mp3_rt.in_len           = 0u;
        g_mp3_rt.cur_fidx         = 0u;
        g_mp3_rt.cur_epoch        = 0u;
        g_mp3_rt.approx_seek_used = 0u;
        g_mp3_rt.catchup_valid    = 0u;
        *data_off                 = 0u;
        *played_frames            = 0u;
        return 0;
    }

    uint32_t target_fidx = mp3_net_to_fidx(target);
    if (target_fidx == 0u) {
        mp3_dec_init(&g_mp3_dec);
        for (unsigned b = 0u; b < 4u; b++) g_mp3_dec.header[b] = g_mp3_rt.info.mpeg_hdr[b];
        g_mp3_rt.in_len           = 0u;
        g_mp3_rt.cur_fidx         = 0u;
        g_mp3_rt.cur_epoch        = 0u;
        g_mp3_rt.approx_seek_used = 0u;
        g_mp3_rt.catchup_valid    = 0u;
        g_mp3_rt.underflow_run    = 0u;
        g_mp3_rt.underflow_bytes  = 0u;
        *data_off                 = 0u;
        *played_frames            = 0u;
        return 0;
    }

    uint32_t max_warm   = player_mp3_max_warmup_frames();
    uint32_t pre_fidx   = (target_fidx > max_warm) ? (target_fidx - max_warm) : 0u;
    uint32_t warm_fidx  = pre_fidx;
    uint32_t warm_off   = 0u;
    uint32_t target_off = 0u;
    uint8_t  use_epoch  = 0u;
    uint32_t est_off    = mp3_seek_byte_offset(&g_mp3_rt.info, target);

    /* If seeking backward locally below an active coarse epoch's origin (outside the exact-indexed prefix),
     * extend epoch_origin backward via verified frame chains so reverse jumps/scrubs stay frame-continuous. */
    if (g_mp3_rt.cur_epoch != 0u && target_fidx < g_mp3_rt.epoch_origin_fidx &&
        target_fidx > g_mp3_rt.max_indexed_fidx &&
        (uint64_t)est_off > (uint64_t)g_mp3_rt.max_indexed_off + (uint64_t)PLAYER_MP3_EXACT_WALK_BYTES) {
        if ((g_mp3_rt.epoch_origin_fidx - target_fidx) <= 2048u) {
            if (player_mp3_extend_epoch_back(pre_fidx) < 0) {
                g_mp3_rt.io_err = 1u;
                return -1;
            }
        }
        if (target_fidx < g_mp3_rt.epoch_origin_fidx && g_mp3_rt.epoch_origin_fidx > 0u) {
            uint32_t prop_off = (uint32_t)(((uint64_t)g_mp3_rt.epoch_origin_off * (uint64_t)target_fidx) /
                                           (uint64_t)g_mp3_rt.epoch_origin_fidx);
            if (est_off > prop_off) {
                est_off = prop_off;
            }
        }
    }

    /* Check if an active coarse epoch already covers target_fidx within local continuity distance */
    int      have_epoch_anchor = 0;
    uint32_t ep_best_fidx      = 0u;
    uint32_t ep_best_off       = 0u;
    if (g_mp3_rt.cur_epoch != 0u && target_fidx >= g_mp3_rt.epoch_origin_fidx) {
        have_epoch_anchor = 1;
        ep_best_fidx      = g_mp3_rt.epoch_origin_fidx;
        ep_best_off       = g_mp3_rt.epoch_origin_off;
        if (g_mp3_rt.epoch_chk_id == g_mp3_rt.cur_epoch) {
            for (uint8_t c = 0u; c < g_mp3_rt.epoch_chk_cnt; c++) {
                if (g_mp3_rt.epoch_chk[c].fidx <= pre_fidx &&
                    g_mp3_rt.epoch_chk[c].fidx > ep_best_fidx) {
                    ep_best_fidx = g_mp3_rt.epoch_chk[c].fidx;
                    ep_best_off  = g_mp3_rt.epoch_chk[c].byte_off;
                }
            }
        }
        if (g_mp3_rt.recent_epoch == g_mp3_rt.cur_epoch) {
            for (uint16_t r = 0u; r < g_mp3_rt.recent_cnt; r++) {
                if (g_mp3_recent[r].fidx <= pre_fidx && g_mp3_recent[r].fidx > ep_best_fidx) {
                    ep_best_fidx = g_mp3_recent[r].fidx;
                    ep_best_off  = g_mp3_recent[r].byte_off;
                }
            }
        }
    }

    if (have_epoch_anchor && target_fidx >= ep_best_fidx &&
        (target_fidx - ep_best_fidx) <= 4096u) {
        /* Preserve active coarse epoch mapping across pause/reroute/scrub/jump even >256 KiB past epoch_origin_off */
        uint32_t eof_fidx = 0u, eof_off = 0u;
        int wrc = player_mp3_walk_headers(ep_best_fidx, ep_best_off, target_fidx, g_mp3_rt.cur_epoch,
                                          &warm_fidx, &warm_off, &target_off, &eof_fidx, &eof_off);
        if (wrc > 0) {
            use_epoch = g_mp3_rt.cur_epoch;
        } else {
            if (player_mp3_coarse_locate(est_off, target_fidx, &warm_fidx, &warm_off, &target_off) < 0) {
                g_mp3_rt.io_err = 1u;
                return -1;
            }
            use_epoch = g_mp3_rt.cur_epoch;
        }
    } else if (target_fidx <= g_mp3_rt.max_indexed_fidx ||
               (uint64_t)est_off <= (uint64_t)g_mp3_rt.max_indexed_off + (uint64_t)PLAYER_MP3_EXACT_WALK_BYTES) {
        /* Exact epoch-0 frame walk from nearest verified anchor / recent frame */
        uint32_t best_fidx = 0u;
        uint32_t best_off  = 0u;
        for (uint16_t a = 0u; a < g_mp3_rt.anchor_cnt; a++) {
            if (g_mp3_anchors[a].fidx <= pre_fidx && g_mp3_anchors[a].fidx >= best_fidx) {
                best_fidx = g_mp3_anchors[a].fidx;
                best_off  = g_mp3_anchors[a].byte_off;
            }
        }
        if (g_mp3_rt.recent_epoch == 0u) {
            for (uint16_t r = 0u; r < g_mp3_rt.recent_cnt; r++) {
                if (g_mp3_recent[r].fidx <= pre_fidx && g_mp3_recent[r].fidx > best_fidx) {
                    best_fidx = g_mp3_recent[r].fidx;
                    best_off  = g_mp3_recent[r].byte_off;
                }
            }
        }
        uint32_t eof_fidx = 0u, eof_off = 0u;
        int wrc = player_mp3_walk_headers(best_fidx, best_off, target_fidx, 0u,
                                          &warm_fidx, &warm_off, &target_off, &eof_fidx, &eof_off);
        if (wrc < 0) {
            g_mp3_rt.io_err = 1u;
            return -1;
        }
        if (wrc == 0) {
            /* Stream physically ended before estimated target_fidx; update exact total and clamp */
            if (eof_fidx == 0u) {
                g_mp3_rt.io_err = 1u;
                return -1;
            }
            uint32_t true_total = mp3_eof_exact_total_samples(eof_fidx, 0u);
            if (true_total > 0u) {
                g_mp3_rt.info.total_samples  = true_total;
                g_mp3_rt.info.duration_ms    = frames_to_ms(true_total, g_mp3_rt.info.sample_rate);
                g_mp3_rt.info.duration_exact = 1u;
            }
            target_fidx = (true_total > 0u) ? mp3_net_to_fidx(true_total - 1u) : (eof_fidx - 1u);
            pre_fidx    = (target_fidx > max_warm) ? (target_fidx - max_warm) : 0u;
            best_fidx   = 0u;
            best_off    = 0u;
            for (uint16_t a = 0u; a < g_mp3_rt.anchor_cnt; a++) {
                if (g_mp3_anchors[a].fidx <= pre_fidx && g_mp3_anchors[a].fidx >= best_fidx) {
                    best_fidx = g_mp3_anchors[a].fidx;
                    best_off  = g_mp3_anchors[a].byte_off;
                }
            }
            if (player_mp3_walk_headers(best_fidx, best_off, target_fidx, 0u,
                                        &warm_fidx, &warm_off, &target_off, &eof_fidx, &eof_off) <= 0) {
                g_mp3_rt.io_err = 1u;
                return -1;
            }
        }
        use_epoch = 0u;
        g_mp3_rt.approx_seek_used = 0u;
        g_mp3_rt.catchup_valid    = 0u;
    } else {
        if (player_mp3_coarse_locate(est_off, target_fidx, &warm_fidx, &warm_off, &target_off) < 0) {
            g_mp3_rt.io_err = 1u;
            return -1;
        }
        use_epoch = g_mp3_rt.cur_epoch;
    }

    /* Warm bit reservoir + IMDCT/QMF synthesis state across the exact [warm_fidx .. target_fidx - 1] frames */
    mp3_dec_init(&g_mp3_dec);
    for (unsigned b = 0u; b < 4u; b++) g_mp3_dec.header[b] = g_mp3_rt.info.mpeg_hdr[b];
    uint32_t cur_read_off = warm_off;
    uint32_t cur_in_len   = 0u;
    uint32_t n_warm       = target_fidx - warm_fidx;

    for (uint32_t w = 0u; w < n_warm; w++) {
        player_mp3_record_frame(warm_fidx + w,
                                (cur_read_off >= cur_in_len) ? (cur_read_off - cur_in_len) : 0u,
                                use_epoch);
        while (cur_in_len < (uint32_t)sizeof(g_mp3_in_buf) && cur_read_off < g_mp3_rt.info.audio_bytes) {
            if (mp3_top_up_buf(g_mp3_rt.vol, g_mp3_rt.ent,
                               g_mp3_rt.info.audio_offset, g_mp3_rt.info.audio_bytes,
                               &cur_read_off, &cur_in_len) < 0) {
                g_mp3_rt.io_err = 1u;
                return -1;
            }
        }
        if (cur_in_len < 4u) {
            g_mp3_rt.io_err = 1u;
            return -1;
        }
        int at_eof = (cur_read_off >= g_mp3_rt.info.audio_bytes) ? 1 : 0;
        mp3_frame_info_t pinfo;
        (void)mp3_decode_frame_ex(&g_mp3_dec, &g_mp3_scratch,
                                  g_mp3_in_buf, (int)cur_in_len, at_eof, g_mp3_dec_pcm, &pinfo);
        if (pinfo.frame_bytes <= 0) {
            g_mp3_rt.io_err = 1u;
            return -1;
        }
        mp3_slide_in_buf((uint32_t)pinfo.frame_bytes, &cur_in_len);
        for (unsigned b = 0u; b < 4u; b++) g_mp3_dec.header[b] = g_mp3_rt.info.mpeg_hdr[b];
    }

    uint32_t landed = (cur_read_off >= cur_in_len) ? (cur_read_off - cur_in_len) : 0u;
    if (landed != target_off) {
        cur_read_off = target_off;
        cur_in_len   = 0u;
    }

    *data_off                = cur_read_off;
    g_mp3_rt.in_len          = cur_in_len;
    g_mp3_rt.cur_fidx        = target_fidx;
    g_mp3_rt.cur_epoch       = use_epoch;
    g_mp3_rt.underflow_run   = 0u;
    g_mp3_rt.underflow_bytes = 0u;
    *played_frames           = mp3_fidx_net_start(target_fidx);
    return 0;
}

/* Incrementally (or synchronously when max_bytes == UINT32_MAX) walk epoch-0 frame headers from
 * a verified epoch-0 anchor at or before the active coarse-epoch physical position using stateless
 * g_mp3_scratch (leaving g_mp3_in_buf, g_mp3_dec, and queued PCM completely untouched).
 * Requires an exact frame-boundary match at cur_frame_off (or origin_off) before rebasing cur_fidx,
 * *played_frames, and g_mp3_recent[] to exact epoch 0.
 * Returns: 1 = resolved cur_epoch -> 0, 0 = partial step (or already epoch 0), -1 = stream/I/O error. */
static int player_mp3_catchup_index(wav_stream_info_t *winfo, ui_model_t *m, uint32_t *dur_ms,
                                    uint32_t data_off, uint32_t *played_frames,
                                    uint32_t unsubmitted_frames, uint32_t max_bytes,
                                    uint32_t *out_origin_fidx)
{
    if (g_mp3_rt.cur_epoch == 0u) {
        return 0;
    }
    _Static_assert(sizeof(g_mp3_scratch) >= 2048u, "mp3_scratch_t >= 2048 B");
    uint8_t *wbuf = (uint8_t *)(void *)&g_mp3_scratch;
    const uint32_t wbuf_cap = 2048u;

    uint32_t want_off    = played_frames
                         ? ((data_off >= g_mp3_rt.in_len) ? (data_off - g_mp3_rt.in_len) : 0u)
                         : g_mp3_rt.epoch_origin_off;
    uint32_t origin_off  = g_mp3_rt.epoch_origin_off;
    uint32_t audio_bytes = g_mp3_rt.info.audio_bytes;

    /* Select highest verified epoch-0 anchor <= want_off (handles backward jumps behind max_indexed_off
     * and behind epoch_origin_off without restarting incremental catch-up). */
    uint32_t wf   = 0u;
    uint32_t woff = 0u;
    for (uint16_t a = 0u; a < g_mp3_rt.anchor_cnt; a++) {
        if (g_mp3_anchors[a].byte_off <= want_off && g_mp3_anchors[a].byte_off >= woff) {
            wf   = g_mp3_anchors[a].fidx;
            woff = g_mp3_anchors[a].byte_off;
        }
    }
    if (g_mp3_rt.max_indexed_off <= want_off && g_mp3_rt.max_indexed_off >= woff) {
        wf   = g_mp3_rt.max_indexed_fidx;
        woff = g_mp3_rt.max_indexed_off;
    }
    if (g_mp3_rt.catchup_valid &&
        g_mp3_rt.catchup_off <= want_off && g_mp3_rt.catchup_off >= woff) {
        wf   = g_mp3_rt.catchup_fidx;
        woff = g_mp3_rt.catchup_off;
    }

    uint32_t slice_start_ms = millis();
    uint32_t start_woff    = woff;
    uint32_t win_base      = 0u;
    uint32_t win_len       = 0u;
    uint32_t true_cur_fidx = 0u;
    int      have_true_cur = 0;
    int      hit_eof       = 0;

    for (;;) {
        if ((wf & 255u) == 0u) {
            wdt_feed();
        }
        if (!g_mp3_rt.epoch_origin_resolved && woff == origin_off) {
            g_mp3_rt.epoch_true_origin_fidx = wf;
            g_mp3_rt.epoch_origin_resolved  = 1u;
        }
        if (!have_true_cur && woff == want_off) {
            true_cur_fidx = wf;
            have_true_cur = 1;
        }
        player_mp3_record_anchor_only(wf, woff);
        g_mp3_rt.catchup_fidx  = wf;
        g_mp3_rt.catchup_off   = woff;
        g_mp3_rt.catchup_valid = 1u;

        if (woff >= want_off) {
            break;
        }
        if (max_bytes != UINT32_MAX && (woff - start_woff) >= max_bytes) {
            return 0;
        }
        if (woff >= audio_bytes) {
            hit_eof = 1;
            break;
        }
        if (audio_bytes - woff < 4u) {
            if (player_mp3_is_zero_tail(woff, (const uint8_t *)0, 0u) <= 0) {
                g_mp3_rt.io_err = 1u;
                return -1;
            }
            hit_eof = 1;
            break;
        }
        if (win_len == 0u || woff < win_base ||
            (uint64_t)woff + 4ull > (uint64_t)win_base + (uint64_t)win_len) {
            /* An unbounded pass is only used when sound is stopped. During playback
             * each 2 KiB window is a separate scheduling decision: leave time to
             * decode the next MPEG frame and to service both outputs. A slow SD
             * read can exceed the slice; never chain another behind it. The exact
             * boundary above is already checkpointed, even when yielding here. */
            if (max_bytes != UINT32_MAX) {
                if ((uint32_t)(millis() - slice_start_ms) >= 4u ||
                    !player_storage_ready(winfo, 0, 0u)) {
                    return 0;
                }
                PH_INDEX_READ();
            }
            uint64_t abs_off     = (uint64_t)g_mp3_rt.info.audio_offset + (uint64_t)woff;
            uint64_t aligned_abs = abs_off & ~511ull;
            uint32_t rd_base     = (aligned_abs >= (uint64_t)g_mp3_rt.info.audio_offset)
                                 ? (uint32_t)(aligned_abs - (uint64_t)g_mp3_rt.info.audio_offset)
                                 : woff;
            uint32_t rem  = audio_bytes - rd_base;
            uint32_t want = (rem > wbuf_cap) ? wbuf_cap : rem;
            uint32_t got  = 0u;
            if (wav_read_aligned(g_mp3_rt.vol, g_mp3_rt.ent,
                                 (uint64_t)g_mp3_rt.info.audio_offset + (uint64_t)rd_base,
                                 wbuf, want, &got) != 0 ||
                (uint64_t)rd_base + (uint64_t)got < (uint64_t)woff + 4ull) {
                g_mp3_rt.io_err = 1u;
                return -1;
            }
            win_base = rd_base;
            win_len  = got;
        }
        const uint8_t *fh = &wbuf[woff - win_base];
        uint32_t avail    = win_len - (woff - win_base);
        if (fh[0] == 0u && fh[1] == 0u && fh[2] == 0u && fh[3] == 0u) {
            if (player_mp3_is_zero_tail(woff, fh, avail) <= 0) {
                g_mp3_rt.io_err = 1u;
                return -1;
            }
            hit_eof = 1;
            break;
        }
        if (!mp3_hdr_same_format(g_mp3_rt.info.mpeg_hdr, fh)) {
            g_mp3_rt.io_err = 1u;
            return -1;
        }
        int flen = mp3_hdr_frame_total_bytes(fh);
        if (flen <= 0 || (uint32_t)flen > audio_bytes - woff) {
            g_mp3_rt.io_err = 1u;
            return -1;
        }
        woff += (uint32_t)flen;
        wf++;
    }

    if (hit_eof && g_mp3_rt.eof && want_off == audio_bytes && !have_true_cur) {
        true_cur_fidx = wf;
        have_true_cur = 1;
    }
    if (!have_true_cur) {
        g_mp3_rt.io_err = 1u;
        return -1;
    }
    if (!played_frames) {
        g_mp3_rt.epoch_true_origin_fidx = true_cur_fidx;
        g_mp3_rt.epoch_origin_resolved  = 1u;
    }
    if (out_origin_fidx) {
        *out_origin_fidx = g_mp3_rt.epoch_true_origin_fidx;
    }

    /* Update stream duration estimate/exact total BEFORE rebasing played_frames so UI pos_ms is never clamped
     * against a stale short prefix estimate. */
    uint32_t ref_wf   = (g_mp3_rt.max_indexed_off > woff) ? g_mp3_rt.max_indexed_fidx : wf;
    uint32_t ref_woff = (g_mp3_rt.max_indexed_off > woff) ? g_mp3_rt.max_indexed_off  : woff;
    if (hit_eof && wf > 0u) {
        uint32_t true_eof_samples    = mp3_eof_exact_total_samples(wf, 0u);
        g_mp3_rt.info.duration_exact = 1u;
        player_mp3_sync_duration(winfo, m, dur_ms, true_eof_samples);
    } else {
        uint32_t min_tot = mp3_fidx_net_start(ref_wf + 1u);
        if (!g_mp3_rt.info.duration_exact && g_mp3_rt.info.declared_frames == 0u &&
            ref_woff > 0u && ref_woff < winfo->data_bytes) {
            uint64_t scaled_fidx = ((uint64_t)ref_wf * (uint64_t)winfo->data_bytes) / (uint64_t)ref_woff;
            if (scaled_fidx > (uint64_t)(ref_wf + 1u)) {
                uint32_t spf   = (g_mp3_rt.info.samples_per_frame > 0u) ? (uint32_t)g_mp3_rt.info.samples_per_frame : 1152u;
                uint32_t max_f = MP3_MAX_TOTAL_SAMPLES / spf;
                uint32_t sf    = (scaled_fidx > (uint64_t)max_f) ? max_f : (uint32_t)scaled_fidx;
                uint32_t stot  = mp3_fidx_net_start(sf);
                if (stot > min_tot) {
                    min_tot = stot;
                }
            }
        }
        if (min_tot > winfo->total_samples) {
            player_mp3_sync_duration(winfo, m, dur_ms, min_tot);
        }
    }

    if (played_frames) {
        uint8_t old_epoch = g_mp3_rt.cur_epoch;
        int64_t delta_f   = (int64_t)true_cur_fidx - (int64_t)g_mp3_rt.cur_fidx;
        if (g_mp3_rt.recent_epoch == old_epoch) {
            for (uint16_t r = 0u; r < g_mp3_rt.recent_cnt; r++) {
                int64_t rf = (int64_t)g_mp3_recent[r].fidx + delta_f;
                g_mp3_recent[r].fidx = (rf > 0) ? (uint32_t)rf : 0u;
            }
            g_mp3_rt.recent_epoch = 0u;
        }
        g_mp3_rt.cur_fidx              = true_cur_fidx;
        g_mp3_rt.cur_epoch             = 0u;
        g_mp3_rt.approx_seek_used      = 0u;
        g_mp3_rt.epoch_chk_id          = 0u;
        g_mp3_rt.epoch_chk_cnt         = 0u;
        g_mp3_rt.epoch_eof_id          = 0u;
        g_mp3_rt.epoch_origin_resolved = 0u;
        g_mp3_rt.catchup_valid         = 0u;
        g_mp3_rt.scrub_seq_valid       = 0u;

        uint32_t true_end = mp3_fidx_net_start(true_cur_fidx);
        if (g_mp3_rt.info.duration_exact && true_end > g_mp3_rt.info.total_samples) {
            true_end = g_mp3_rt.info.total_samples;
        }
        *played_frames = (true_end > unsubmitted_frames) ? (true_end - unsubmitted_frames) : 0u;
    }
    return 1;
}

static int player_m4a_read_cb(void *user, uint64_t offset, uint8_t *dst, uint32_t len, uint32_t *out_got)
{
    const player_m4a_rt_t *rt = (const player_m4a_rt_t *)user;
    return wav_read_aligned(rt->vol, rt->ent, offset, dst, len, out_got);
}

static uint32_t m4a_fidx_net_start(uint32_t fidx)
{
    uint64_t raw  = (uint64_t)fidx * (uint64_t)M4A_SAMPLES_PER_FRAME;
    uint64_t lead = (uint64_t)g_m4a_rt.info.lead_skip;
    uint64_t net  = (raw > lead) ? (raw - lead) : 0ull;
    return (net > (uint64_t)g_m4a_rt.info.total_samples) ? g_m4a_rt.info.total_samples : (uint32_t)net;
}

static uint32_t m4a_net_to_fidx(uint32_t net_sample)
{
    if (g_m4a_rt.info.sample_count == 0u) {
        return 0u;
    }
    uint64_t raw  = (uint64_t)net_sample + (uint64_t)g_m4a_rt.info.lead_skip;
    uint64_t fidx = raw / (uint64_t)M4A_SAMPLES_PER_FRAME;
    return (fidx >= (uint64_t)g_m4a_rt.info.sample_count) ? (g_m4a_rt.info.sample_count - 1u) : (uint32_t)fidx;
}

static void player_m4a_format_chap_tag(char *dst, int cap, uint32_t idx_1based, uint32_t total)
{
    if (!dst || cap <= 0) return;
    char tmp[16];
    int  p = 0;
    uint32_t vals[2] = { idx_1based, total };
    for (int v = 0; v < 2; v++) {
        if (v == 1) {
            if (p + 1 >= cap) break;
            dst[p++] = '/';
        }
        uint32_t x = vals[v];
        int n = 0;
        do {
            tmp[n++] = (char)('0' + (x % 10u));
            x /= 10u;
        } while (x > 0u && n < (int)sizeof(tmp));
        while (n > 0 && p + 1 < cap) {
            dst[p++] = tmp[--n];
        }
    }
    dst[p] = '\0';
}

static int player_m4a_sync_chapter_tag(ui_model_t *m, uint32_t heard_sample)
{
    if (!m || !g_m4a_rt.own_ctx_tag || g_m4a_ws.demux.chap_cnt <= 1u) {
        return 0;
    }
    uint8_t ch = m4a_chapter_for_sample(&g_m4a_ws.demux, heard_sample);
    if (ch != g_m4a_rt.last_chap_idx || m->play_ctx_tag[0] == '\0') {
        g_m4a_rt.last_chap_idx = ch;
        player_m4a_format_chap_tag(m->play_ctx_tag, (int)sizeof(m->play_ctx_tag),
                                   (uint32_t)ch + 1u, (uint32_t)g_m4a_ws.demux.chap_cnt);
        return 1;
    }
    return 0;
}

static int m4a_decode_next(uint32_t *io_fidx, int16_t *out_pcm)
{
    uint64_t lead    = (uint64_t)g_m4a_rt.info.lead_skip;
    uint64_t net_lim = lead + (uint64_t)g_m4a_rt.info.total_samples;
    uint32_t nch     = (uint32_t)g_m4a_rt.info.channels;

    while (*io_fidx < g_m4a_rt.info.sample_count) {
        uint32_t fidx      = *io_fidx;
        uint64_t raw_start = (uint64_t)fidx * (uint64_t)M4A_SAMPLES_PER_FRAME;
        if (raw_start >= net_lim) {
            *io_fidx = g_m4a_rt.info.sample_count;
            return 0;
        }
        uint32_t off = 0u, sz = 0u, got = 0u;
        if (m4a_demux_locate(&g_m4a_ws.demux, &g_m4a_rt.info, player_m4a_read_cb, &g_m4a_rt,
                             fidx, &off, &sz) != 0) {
            return -1;
        }
        if (wav_read_aligned(g_m4a_rt.vol, g_m4a_rt.ent, (uint64_t)off,
                             g_m4a_ws.mid.io.in_buf, sz, &got) != 0 || got != sz) {
            return -1;
        }
        *io_fidx = fidx + 1u;

        PH_BEGIN();
        int dec_n = m4a_aac_decode_frame(&g_m4a_ws, sz);
        PH_END(dec);
        PH_BLOCK();
        if (dec_n < 0) {
            if (fidx == 0u || ++g_m4a_rt.bad_frame_run > 16u) {
                return -1;
            }
            m4a_aac_dec_reset(&g_m4a_ws.dec);
            for (uint32_t i = 0u; i < M4A_SAMPLES_PER_FRAME * nch; i++) {
                out_pcm[i] = 0;
            }
            dec_n = (int)M4A_SAMPLES_PER_FRAME;
        } else {
            g_m4a_rt.bad_frame_run = 0u;
        }

        uint64_t raw_end = raw_start + (uint64_t)(uint32_t)dec_n;
        if (raw_end <= lead) {
            continue;
        }
        if (raw_end > net_lim) {
            raw_end = net_lim;
        }
        uint32_t head_trim  = (raw_start < lead) ? (uint32_t)(lead - raw_start) : 0u;
        uint32_t out_frames = (uint32_t)(raw_end - (raw_start + (uint64_t)head_trim));
        if (out_frames == 0u) {
            continue;
        }
        if (head_trim > 0u) {
            for (uint32_t i = 0u; i < out_frames * nch; i++) {
                out_pcm[i] = out_pcm[(head_trim * nch) + i];
            }
        }
        return (int)out_frames;
    }
    return 0;
}

static int player_m4a_seek(uint32_t target, uint32_t *data_off, uint32_t *played_frames)
{
    g_m4a_rt.scrub_seq_valid = 0u;
    g_m4a_rt.bad_frame_run   = 0u;
    uint32_t want_fidx = m4a_net_to_fidx(target);
    m4a_aac_dec_reset(&g_m4a_ws.dec);
    if (want_fidx > 0u) {
        uint32_t pre_off = 0u, pre_sz = 0u, pre_got = 0u;
        if (m4a_demux_locate(&g_m4a_ws.demux, &g_m4a_rt.info, player_m4a_read_cb, &g_m4a_rt,
                             want_fidx - 1u, &pre_off, &pre_sz) != 0) {
            return -1;
        }
        if (wav_read_aligned(g_m4a_rt.vol, g_m4a_rt.ent, (uint64_t)pre_off,
                             g_m4a_ws.mid.io.in_buf, pre_sz, &pre_got) != 0 || pre_got != pre_sz) {
            return -1;
        }
        PH_BEGIN();
        (void)m4a_aac_decode_frame(&g_m4a_ws, pre_sz);
        PH_END(dec);
        PH_BLOCK();
    }
    g_m4a_rt.cur_fidx = want_fidx;
    g_m4a_rt.eof      = 0u;
    *data_off         = 0u;
    *played_frames    = m4a_fidx_net_start(want_fidx);
    return 0;
}

static int player_seek_to_frame(const wav_stream_info_t *winfo, uint64_t target,
                                uint32_t *data_off, uint32_t *played_frames)
{
    if (target >= (uint64_t)winfo->total_samples) {
        target = (winfo->total_samples > 0u) ? (uint64_t)(winfo->total_samples - 1u) : 0u;
    }
    if (winfo->format_tag == PLAYER_FMT_MP3) {
#if defined(OPENFW_PROFILE_PLAY) && OPENFW_PROFILE_PLAY
        uint32_t start = millis();
#endif
        int rc = player_mp3_seek((uint32_t)target, data_off, played_frames);
#if defined(OPENFW_PROFILE_PLAY) && OPENFW_PROFILE_PLAY
        /* One marker per reposition, not per scrub grain. */
        openfw_log_puts("PS mp3 t="); openfw_log_u32(millis());
        openfw_log_puts(" pos_s="); openfw_log_u32((uint32_t)target / winfo->sample_rate);
        openfw_log_puts(" seek_ms="); openfw_log_u32(millis() - start);
        openfw_log_puts(" coarse="); openfw_log_u32(g_mp3_rt.cur_epoch != 0u);
        openfw_log_putc('\n');
#endif
        return rc;
    }
    if (winfo->format_tag == PLAYER_FMT_M4A) {
        return player_m4a_seek((uint32_t)target, data_off, played_frames);
    }
    uint64_t off64;
    if (winfo->format_tag == WAV_FMT_PCM) {
        off64          = target * (uint64_t)winfo->block_align;
        *played_frames = (uint32_t)target;
    } else {
        uint32_t spb     = (winfo->samples_per_block > 0u) ? (uint32_t)winfo->samples_per_block : 1u;
        uint64_t blk_idx = target / (uint64_t)spb;
        off64            = blk_idx * (uint64_t)winfo->block_align;
        *played_frames   = (uint32_t)(blk_idx * (uint64_t)spb);
    }
    if (off64 > (uint64_t)winfo->data_bytes) {
        off64 = (uint64_t)winfo->data_bytes;
    }
    *data_off = (uint32_t)off64;
    return 0;
}

uint32_t player_jump_target(uint32_t pos, uint32_t total, uint32_t sample_rate, int dir, uint32_t jump_sec)
{
    uint64_t step = (uint64_t)jump_sec * sample_rate;
    if (pos > total) {
        pos = total;
    }
    if (dir < 0) {
        return (step >= pos) ? 0u : (uint32_t)(pos - step);
    }
    return (step >= (uint64_t)(total - pos)) ? total : (uint32_t)(pos + step);
}

int64_t player_scrub_advance(int64_t pos, uint32_t total, int speed, uint32_t sample_rate,
                             uint32_t elapsed_ms, uint32_t *rem_milli)
{
    uint32_t rate = (uint32_t)(speed < 0 ? -speed : speed);
    uint64_t milli = (uint64_t)elapsed_ms * rate * sample_rate + *rem_milli;
    int64_t frames = (int64_t)(milli / 1000u);
    *rem_milli = (uint32_t)(milli % 1000u);
    pos += speed < 0 ? -frames : frames;
    if (pos > 0 && pos < (int64_t)total) return pos;
    *rem_milli = 0;
    return pos <= 0 ? 0 : (int64_t)total;
}

/*
 * Speed-dial engine for every speed except 1x (which is normal playback).
 * scrub_start() begins at a source position, scrub_set_speed() requests a new
 * signed speed (applied at the next grain boundary), scrub_heard() is the
 * position being heard now, and scrub_done() says the engine ran into the start
 * or end of the file. |speed| < UI_SPEED_SILENT plays WSOLA grains; faster
 * speeds read nothing and clock the position from millis().
 *
 * Both directions use the normal PCM/IMA staging buffers. Read a group of
 * complete codec blocks, decode forwards, then walk the PCM in either direction.
 */
#define SCRUB_SEGS 8u
typedef struct {
    int speed;               /* signed source frames per output frame; 0 = engine off */
    int target;              /* requested speed, applied at a grain boundary */
    unsigned fade;           /* 1: the next grain fades out before silence, 2: it did */
    int fade_in;             /* the next grain fades in after silence */
    uint32_t submitted;
    struct { uint32_t start; int speed; } seg[SCRUB_SEGS]; /* speed of submitted frames */
    uint32_t seg_n;          /* segments recorded; seg[(seg_n - 1) % SCRUB_SEGS] is current */
    int64_t next;            /* source boundary after the last submitted sample */
    uint32_t cache_start;
    uint32_t cache_frames;
    uint32_t pending_pos;
    uint32_t pending_count;
    uint32_t overlap;
    unsigned aac_left;       /* consecutive AUs left in the current forward stereo grain */
    uint32_t silent_ms;      /* silent clock: last time next was advanced */
    uint32_t silent_rem;     /* sub-frame remainder of the silent clock */
    int64_t cont;            /* source boundary right after the last grain's audio */
    int cont_speed;          /* speed of the grain that set cont */
    int prime;               /* seed the overlap with the 1x audio still queued */
    int finished;
    int read_error;
} scrub_t;

static int scrub_silent(int speed)
{
    return speed >= UI_SPEED_SILENT || speed <= -UI_SPEED_SILENT;
}

/* Start at source boundary pos. queued_1x frames of normal playback are still in
 * the DAC queue and end at pos: they keep playing, and the first grain crossfades
 * from their continuation, so nothing clicks. With nothing queued (paused, at the
 * end) the first grain fades in instead. */
static void scrub_start(scrub_t *s, int speed, uint32_t pos, uint32_t queued_1x, uint32_t now_ms)
{
    *s = (scrub_t){ .speed = speed, .target = speed, .next = pos, .silent_ms = now_ms,
                    .submitted = queued_1x, .seg_n = 1 };
    s->seg[0].speed = speed;
    if (queued_1x) {
        s->seg[0].speed = 1;
        s->seg[1].start = queued_1x;
        s->seg[1].speed = speed;
        s->seg_n = 2;
        s->prime = 1;
    } else {
        s->fade_in = 1;
    }
}

static void scrub_set_speed(scrub_t *s, int speed)
{
    s->target = speed;
}

/* At a grain boundary: switch to the requested speed. Going silent first plays
 * one more grain at the old speed, faded to zero, so the DAC stops cleanly. */
static void scrub_apply(scrub_t *s, uint32_t now_ms)
{
    if (s->target == s->speed) {
        s->fade = 0;
        return;
    }
    int was_silent = scrub_silent(s->speed), silent = scrub_silent(s->target);
    if (!was_silent && silent && s->fade < 2u && !s->finished) {
        s->fade = 1u;
        return;
    }
    if (was_silent && !silent) s->fade_in = 1;
    if (was_silent) s->overlap = 0; /* else crossfade from the old grain's continuation */
    s->fade = 0;
    s->finished = 0;
    if (s->seg[(s->seg_n - 1u) % SCRUB_SEGS].start != s->submitted) s->seg_n++;
    s->seg[(s->seg_n - 1u) % SCRUB_SEGS].start = s->submitted;
    s->seg[(s->seg_n - 1u) % SCRUB_SEGS].speed = s->target;
    s->speed = s->target;
    s->silent_ms = now_ms;
    s->silent_rem = 0;
}

/* Source position under the DAC: walk the queued frames back through the speeds
 * they were generated at. */
static uint32_t scrub_heard(const scrub_t *s, uint32_t total)
{
    uint32_t left = aout_queued_frames();
    uint32_t end = s->submitted;
    uint32_t n = s->seg_n < SCRUB_SEGS ? s->seg_n : SCRUB_SEGS;
    int64_t distance = 0;
    for (uint32_t i = 0; i < n && left; i++) {
        uint32_t k = (s->seg_n - 1u - i) % SCRUB_SEGS;
        uint32_t frames = end - s->seg[k].start;
        if (frames > left || i + 1u == n) frames = left;
        distance += (int64_t)s->seg[k].speed * frames;
        left -= frames;
        end = s->seg[k].start;
    }
    int64_t pos = s->next - distance;
    if (pos < 0) return 0;
    if (pos > total) return total;
    return (uint32_t)pos;
}

/* Back at 1x: a whole 1x grain went out and only 1x grains are queued, so normal
 * playback can take over at cont without a flush (sample-continuous). */
static int scrub_at_1x(const scrub_t *s)
{
    return s->speed == 1 && s->target == 1 && s->cont_speed == 1 && !s->pending_count &&
           !s->finished && s->submitted - s->seg[(s->seg_n - 1u) % SCRUB_SEGS].start >= aout_queued_frames();
}

/* The engine reached the file start (reverse) or end (forward) and the DAC is empty. */
static int scrub_done(const scrub_t *s, uint32_t total)
{
    if (aout_is_busy()) return 0;
    if (scrub_silent(s->speed)) return s->speed > 0 ? s->next >= (int64_t)total : s->next <= 0;
    return s->finished;
}

/* Preserve a short final ADPCM block for the decoder to validate. */
static uint32_t wav_chunk_size(const wav_stream_info_t *w, uint32_t rem)
{
    uint32_t chunk = sizeof(g_file_buf);
    if (w->format_tag == WAV_FMT_IMA_ADPCM) {
        uint32_t frames_cap = (uint32_t)(sizeof(g_dec_pcm) / sizeof(g_dec_pcm[0])) / w->channels;
        uint32_t blocks = frames_cap / w->samples_per_block;
        if (blocks * w->block_align < chunk) chunk = blocks * w->block_align;
    }
    if (chunk > rem) chunk = rem;
    if (w->format_tag == WAV_FMT_PCM || chunk >= w->block_align) {
        chunk -= chunk % w->block_align;
    } else if (chunk < (uint32_t)w->channels * 4u) {
        chunk = 0u;
    }
    return chunk;
}

static uint32_t decode_blocks(const wav_stream_info_t *w, const uint8_t *raw, uint32_t bytes, int16_t *out)
{
    uint32_t decoded = 0;
    uint32_t capacity = (sizeof(g_dec_pcm) / sizeof(g_dec_pcm[0])) / w->channels;
    for (uint32_t off = 0; off < bytes; off += w->block_align) {
        uint32_t len = bytes - off;
        if (len > w->block_align) len = w->block_align;
        int n = wav_decode_ima_adpcm_block(raw + off, (uint16_t)len, w->channels,
                                           out + decoded * w->channels, capacity - decoded);
        if (n <= 0) break;
        decoded += (uint32_t)n;
    }
    return decoded;
}

static uint32_t wav_read_chunk(exfat_vol_t *vol, const exfat_entry_t *file, const wav_stream_info_t *w,
                               uint32_t off, uint32_t bytes, int16_t *out)
{
    uint64_t pos = (uint64_t)w->data_offset + off;
    uint32_t got;
    if (w->format_tag == WAV_FMT_PCM) {
        if (wav_read_aligned(vol, file, pos, (uint8_t *)out, bytes, &got) || got != bytes) return 0u;
        return bytes / w->block_align;
    }

    /* A 94-byte header puts every full sector two bytes off DMA word
     * alignment. IMA chunks usually occupy only half the raw buffer.
     * Read enclosing sectors in one batch when they fit. The reader
     * clamps at file size and only the requested bytes reach the decoder. */
    uint32_t prefix = (uint32_t)pos & 511u;
    uint32_t span = (prefix + bytes + 511u) & ~511u;
    if (span > sizeof(g_file_buf) || bytes < 512u) {
        prefix = 0u;
        span = bytes;
    }
    if (wav_read_aligned(vol, file, pos - prefix, g_file_buf, span, &got) || got < prefix + bytes) return 0u;
    return decode_blocks(w, g_file_buf + prefix, bytes, out);
}

#if PLAYER_BT
typedef struct {
    exfat_vol_t *vol;
    const exfat_entry_t *file;
    const wav_stream_info_t *w;
    const int16_t *primary;
    uint32_t primary_start, primary_count;
    uint32_t start, count;
} wired_wav_t;

/* The primary reader may have an entire unsent chunk while BT is blocked.
 * PCM lives in g_file_buf, so read directly into the secondary cache. IMA
 * lives in g_dec_pcm, so its raw input buffer is free between decodes.
 * Both readers use the same validated file bounds and aligned sector cache. */
static int wired_wav_read(void *ctx, uint32_t frame, uint32_t frames, int16_t *lr)
{
    wired_wav_t *r = ctx;
    const wav_stream_info_t *w = r->w;
    int ima = w->format_tag == WAV_FMT_IMA_ADPCM;
    _Static_assert(sizeof(g_wired_pcm) == sizeof(g_dec_pcm), "WAV reader capacity");
    while (frames) {
        /* A full ring often leaves the next few blocks already decoded in
         * the player's current buffer. Use those before going back to SD. */
        int primary = frame >= r->primary_start && frame - r->primary_start < r->primary_count;
        if (!primary && (frame < r->start || frame - r->start >= r->count)) {
            uint32_t spb = ima ? w->samples_per_block : 1u;
            uint32_t block = frame / spb;
            uint32_t off = block * w->block_align;
            if (off >= w->data_bytes) return -1;
            uint32_t len = wav_chunk_size(w, w->data_bytes - off);
            if (!len) return -1;
            r->start = block * spb;
            r->count = wav_read_chunk(r->vol, r->file, w, off, len, g_wired_pcm);
            if (frame - r->start >= r->count) return -1;
        }
        uint32_t pos = frame - (primary ? r->primary_start : r->start);
        uint32_t n = (primary ? r->primary_count : r->count) - pos;
        if (n > frames) n = frames;
        const int16_t *pcm = (primary ? r->primary : g_wired_pcm) + pos * w->channels;
        for (uint32_t i = 0; i < n; i++, pcm += w->channels) {
            *lr++ = pcm[0];
            *lr++ = pcm[w->channels - 1u];
        }
        frames -= n;
        frame += n;
    }
    return 0;
}
#endif

static int scrub_load(scrub_t *s, exfat_vol_t *vol, const exfat_entry_t *file,
                      const wav_stream_info_t *w, uint32_t frame)
{
    if (w->format_tag == PLAYER_FMT_MP3) {
        if (frame >= w->total_samples) {
            return 0;
        }
        uint32_t want_fidx = mp3_net_to_fidx(frame);
        uint32_t f_net     = mp3_fidx_net_start(want_fidx);
        if (!g_mp3_rt.scrub_seq_valid || g_mp3_rt.scrub_cur_fidx != want_fidx) {
            uint32_t actual_pf = 0u;
            if (player_mp3_seek(f_net, &g_mp3_rt.scrub_off, &actual_pf) < 0) {
                g_mp3_rt.scrub_seq_valid = 0u;
                s->read_error = 1;
                return 0;
            }
            g_mp3_rt.scrub_in_len   = g_mp3_rt.in_len;
            g_mp3_rt.scrub_cur_fidx = g_mp3_rt.cur_fidx;
            g_mp3_rt.scrub_epoch    = g_mp3_rt.cur_epoch;
        }
        uint32_t cur_net = mp3_fidx_net_start(g_mp3_rt.scrub_cur_fidx);
        int n = mp3_decode_next(vol, file, w->data_offset, w->data_bytes,
                                &g_mp3_rt.scrub_off, &g_mp3_rt.scrub_in_len,
                                &g_mp3_rt.scrub_cur_fidx, g_mp3_rt.scrub_epoch,
                                g_mp3_dec_pcm);
        if (n < 0) {
            g_mp3_rt.scrub_seq_valid = 0u;
            s->read_error = 1;
            return 0;
        }
        if (n == 0) {
            g_mp3_rt.scrub_seq_valid = 0u;
            return 0;
        }
        s->cache_start  = cur_net;
        s->cache_frames = (uint32_t)n;
        g_mp3_rt.scrub_seq_valid = 1u;
        if (frame < s->cache_start || (frame - s->cache_start) >= s->cache_frames) {
            return 0;
        }
        return 1;
    }
    if (w->format_tag == PLAYER_FMT_M4A) {
        if (frame >= w->total_samples) {
            return 0;
        }
        uint32_t want_fidx = m4a_net_to_fidx(frame);
        uint32_t f_net     = m4a_fidx_net_start(want_fidx);
        if (!g_m4a_rt.scrub_seq_valid || g_m4a_rt.scrub_cur_fidx != want_fidx) {
            uint32_t dummy_off = 0u, actual_pf = 0u;
            if (player_m4a_seek(f_net, &dummy_off, &actual_pf) < 0) {
                g_m4a_rt.scrub_seq_valid = 0u;
                s->read_error = 1;
                return 0;
            }
            g_m4a_rt.scrub_cur_fidx = g_m4a_rt.cur_fidx;
        }
        uint32_t cur_net = m4a_fidx_net_start(g_m4a_rt.scrub_cur_fidx);
        int n = m4a_decode_next(&g_m4a_rt.scrub_cur_fidx, g_m4a_ws.dec_pcm);
        if (n < 0) {
            g_m4a_rt.scrub_seq_valid = 0u;
            s->read_error = 1;
            return 0;
        }
        if (n == 0) {
            g_m4a_rt.scrub_seq_valid = 0u;
            return 0;
        }
        s->cache_start  = cur_net;
        s->cache_frames = (uint32_t)n;
        g_m4a_rt.scrub_seq_valid = 1u;
        if (frame < s->cache_start || (frame - s->cache_start) >= s->cache_frames) {
            return 0;
        }
        return 1;
    }
    uint32_t blocks = sizeof(g_file_buf) / w->block_align;
    if (w->format_tag == WAV_FMT_IMA_ADPCM) {
        uint32_t fit = (sizeof(g_dec_pcm) / sizeof(g_dec_pcm[0])) /
                       (w->samples_per_block * (uint32_t)w->channels);
        if (blocks > fit) blocks = fit;
    }
    uint32_t span = blocks * w->samples_per_block;
    s->cache_start = frame - frame % span;
    uint64_t off = (uint64_t)(s->cache_start / w->samples_per_block) * w->block_align;
    if (off >= w->data_bytes) return 0;
    uint32_t len = w->data_bytes - (uint32_t)off;
    if (len > blocks * w->block_align) len = blocks * w->block_align;
    uint32_t got = 0;
    if (exfat_read_file(vol, file, w->data_offset + off, g_file_buf, len, &got) || got != len) {
        s->read_error = 1;
        return 0;
    }
    s->cache_frames = w->format_tag == WAV_FMT_PCM ? len / w->block_align
                                                  : decode_blocks(w, g_file_buf, len, g_dec_pcm);
    if (s->cache_frames == 0u || (frame - s->cache_start) >= s->cache_frames) {
        s->read_error = 1;
        return 0;
    }
    return 1;
}

/* Copy at the original sample rate, preserving stereo pairs in reverse. */
static int scrub_copy(scrub_t *s, exfat_vol_t *vol, const exfat_entry_t *file,
                      const wav_stream_info_t *w, const int16_t *pcm,
                      int64_t frame, int direction, int16_t *out, uint32_t count)
{
    while (count) {
        uint32_t index = (uint32_t)frame - s->cache_start;
        if (index >= s->cache_frames) {
            if (!scrub_load(s, vol, file, w, (uint32_t)frame)) return 0;
            index = (uint32_t)frame - s->cache_start;
        }
        uint32_t run = direction > 0 ? s->cache_frames - index : index + 1u;
        if (run > count) run = count;
        for (uint32_t n = 0; n < run; n++) {
            const int16_t *sample = pcm + index * w->channels;
            *out++ = sample[0];
            *out++ = sample[w->channels - 1];
            index += direction;
        }
        frame += (int32_t)run * direction;
        count -= run;
    }
    return 1;
}

/* Search a short window for the best match to both channels of the old tail.
 * Sparse comparisons bound CPU time; the splice itself is sample-accurate. */
static OPENFW_UI_FASTFUNC __attribute__((noinline)) uint32_t scrub_match(const int16_t *tx_buf, uint32_t search, uint32_t overlap)
{
    uint32_t best = 0, best_error = UINT32_MAX;
    uint32_t stride = 1u + overlap / 32u;
    for (uint32_t shift = 0; shift <= search; shift++) {
        uint32_t error = 0;
        for (uint32_t i = 0; i < overlap; i += stride) {
            for (unsigned ch = 0; ch < 2; ch++) {
                int diff = tx_buf[2u * (i + shift) + ch] - g_scrub_tail[2u * i + ch];
                error += (uint32_t)(diff < 0 ? -diff : diff);
            }
            if (error >= best_error) break;
        }
        if (error < best_error) {
            best_error = error;
            best = shift;
        }
    }
    return best;
}

static void scrub_blend(int16_t *tx_buf, uint32_t blend)
{
    for (uint32_t i = 0; i < blend; i++) {
        for (unsigned ch = 0; ch < 2; ch++) {
            uint32_t k = 2u * i + ch;
            int32_t delta = (int32_t)tx_buf[k] - g_scrub_tail[k];
            tx_buf[k] = (int16_t)(g_scrub_tail[k] + delta * (int32_t)(i + 1u) / (int32_t)blend);
        }
    }
}

/* One 44.1 kHz AAC access unit supplies 23 ms of music. Searching, then
 * rereading a 384-frame grain across AU boundaries can cost several full
 * decodes for 9 ms of output. Instead decode consecutive AUs in place.
 * Only the join needs a seek and the AAC predictor's one AU of pre-roll.
 * The file clock still advances by exactly speed * submitted frames.
 * Keep the original small grains for speech and reverse. */
#define SCRUB_AAC_UNITS 4u
#define SCRUB_AAC_RECOVERY_UNITS 7u

static int scrub_aac_forward(scrub_t *s, exfat_vol_t *vol, const exfat_entry_t *file,
                             const wav_stream_info_t *w, int16_t *pcm)
{
    if (s->next < 0 || s->next >= w->total_samples) return 0;
    uint32_t pos = (uint32_t)s->next;
    uint32_t limit = 1u + (w->total_samples - pos - 1u) / (uint32_t)s->speed;
    uint32_t frame = pos;
    if (s->aac_left || (s->speed == 1 && s->cont_speed == 1)) {
        frame = (uint32_t)s->cont;
    } else if (s->speed > 1) {
        /* Start the grain at an AU boundary. Matching its first few ms
         * against the previous continuation never needs another decode. */
        frame = m4a_fidx_net_start(m4a_net_to_fidx(pos));
        /* A low output queue needs fewer seeks. Extend this grain only
         * until the next join. A key can still end it at the next AU. */
        s->aac_left = aout_has_read_slack(1u, w->sample_rate / 10u)
                    ? SCRUB_AAC_UNITS : SCRUB_AAC_RECOVERY_UNITS;
    }
    if (frame >= w->total_samples) return 0;
    if (frame - s->cache_start >= s->cache_frames &&
        !scrub_load(s, vol, file, w, frame)) return 0;

    uint32_t offset = frame - s->cache_start;
    uint32_t count = s->cache_frames - offset;
    uint32_t blend = s->overlap;
    if (blend > count) blend = count;
    if (blend > limit) blend = limit;
    if (blend) {
        uint32_t search = count - blend;
        if (search > 128u) search = 128u;
        uint32_t shift = scrub_match(pcm + 2u * offset, search, blend);
        offset += shift;
        count -= shift;
        scrub_blend(pcm + 2u * offset, blend);
    }
    s->overlap = 0;
    if (s->aac_left) s->aac_left--;
    if (s->target != s->speed || s->fade) s->aac_left = 0;
    if (count >= limit) {
        count = limit;
        s->aac_left = 0;
    } else if (!s->aac_left && s->speed > 1 && count > SCRUB_OVERLAP_MAX) {
        count -= SCRUB_OVERLAP_MAX;
        s->overlap = SCRUB_OVERLAP_MAX;
        __builtin_memcpy(g_scrub_tail, pcm + 2u * (offset + count), sizeof(g_scrub_tail));
    }
    s->cont = s->cache_start + offset + count;
    s->cont_speed = s->speed;
    s->pending_pos = offset;
    s->pending_count = count;
    /* A blended block is no longer a pristine seek cache. It remains
     * live until the output has consumed every pending frame. */
    s->cache_frames = 0;
    return 1;
}

/* Waveform-similarity overlap-add: advance the file clock at seek speed, but play
 * contiguous audio at 1x inside each grain. Align then crossfade the joins. */
static int scrub_grain(scrub_t *s, exfat_vol_t *vol, const exfat_entry_t *file,
                       const wav_stream_info_t *w, const int16_t *pcm,
                       int16_t *tx_buf, uint32_t tx_cap_frames)
{
    int direction = s->speed > 0 ? 1 : -1;
    int64_t frame = s->next - (direction < 0);
    if (frame < 0 || frame >= w->total_samples) return 0;
    uint32_t available = direction > 0 ? w->total_samples - (uint32_t)frame : (uint32_t)frame + 1u;
    uint32_t hop = w->sample_rate / 32u;
    if (hop > tx_cap_frames) hop = tx_cap_frames;
    uint32_t rate = (uint32_t)(direction * s->speed);
    uint32_t output_left = 1u + (available - 1u) / rate;
    if (hop > output_left) hop = output_left;
    uint32_t blend = s->overlap < hop ? s->overlap : hop;
    uint32_t shift = 0;
    if (blend) {
        uint32_t search = w->sample_rate / 80u;
        if (search > tx_cap_frames - blend) search = tx_cap_frames - blend;
        if (search > available - hop) search = available - hop;
        if (!scrub_copy(s, vol, file, w, pcm, frame, direction, tx_buf, search + blend)) return 0;
        shift = scrub_match(tx_buf, search, blend);
    }
    frame += direction * (int32_t)shift;
    s->cont = frame + direction * (int32_t)hop; /* used for forward 1x hand-over */
    s->cont_speed = s->speed;
    if (!scrub_copy(s, vol, file, w, pcm, frame, direction, tx_buf, hop)) return 0;
    scrub_blend(tx_buf, blend);
    uint32_t tail = w->sample_rate / 160u;
    if (tail > SCRUB_OVERLAP_MAX) tail = SCRUB_OVERLAP_MAX;
    if (tail > available - shift - hop) tail = available - shift - hop;
    if (!scrub_copy(s, vol, file, w, pcm, frame + direction * (int32_t)hop, direction,
                    g_scrub_tail, tail)) return 0;
    s->overlap = tail;
    s->pending_count = hop;
    s->pending_pos = 0;
    return 1;
}

static void scrub_ramp(int16_t *tx_buf, uint32_t count, int up)
{
    for (uint32_t i = 0; i < count; i++) {
        int32_t gain = (int32_t)(up ? i + 1u : count - 1u - i);
        for (unsigned ch = 0; ch < 2u; ch++) {
            int16_t *v = &tx_buf[2u * i + ch];
            *v = (int16_t)((int32_t)*v * gain / (int32_t)count);
        }
    }
}

static void scrub_queue(scrub_t *s, exfat_vol_t *vol, const exfat_entry_t *file,
                        const wav_stream_info_t *w, const int16_t *pcm,
                        int16_t *tx_buf, uint32_t tx_cap_frames, uint32_t now_ms)
{
    for (unsigned slot = 0; slot < AUDIO_DAC_QUEUE_SLOTS; slot++) {
        if (!s->pending_count && !s->aac_left) scrub_apply(s, now_ms);
        if (!s->pending_count && scrub_at_1x(s)) return; /* hand over to normal playback */
        if (scrub_silent(s->speed)) {
            /* Nothing is read or submitted. Hold the clock while the faded grain
             * drains (scrub_heard walks through it), then advance in real time. */
            if (!aout_is_busy()) {
                s->next = player_scrub_advance(s->next, w->total_samples, s->speed, w->sample_rate,
                                               now_ms - s->silent_ms, &s->silent_rem);
            }
            s->silent_ms = now_ms;
            return;
        }
        int grouped = w->format_tag == PLAYER_FMT_M4A && w->channels == 2u &&
                      w->sample_rate >= 32000u && s->speed > 0;
        int16_t *out = grouped ? g_m4a_ws.dec_pcm : tx_buf;
        if (!s->pending_count) {
            if (s->prime) {
                /* Seed the WSOLA overlap with the audio normal playback would play next. */
                s->prime = 0;
                uint32_t tail = w->sample_rate / 160u;
                if (tail > SCRUB_OVERLAP_MAX) tail = SCRUB_OVERLAP_MAX;
                if (s->next + tail <= (int64_t)w->total_samples &&
                    scrub_copy(s, vol, file, w, pcm, s->next, 1, g_scrub_tail, tail)) {
                    s->overlap = tail;
                } else if (s->read_error) {
                    break;
                } else {
                    s->fade_in = 1;
                }
            }
            if (s->finished || !(grouped ? scrub_aac_forward(s, vol, file, w, out)
                                        : scrub_grain(s, vol, file, w, pcm, out, tx_cap_frames))) {
                if (!s->read_error) {
                    s->finished = 1; /* End of this directional pass. */
                }
                break;
            }
            if (s->fade == 1u) {
                scrub_ramp(out + 2u * s->pending_pos, s->pending_count, 0);
                s->fade = 2u;
            } else if (s->fade_in) {
                scrub_ramp(out + 2u * s->pending_pos, s->pending_count, 1);
            }
            s->fade_in = 0;
        }
        PH_BEGIN();
        int sent = aout_write(out + 2u * s->pending_pos, s->pending_count, 2);
        PH_END(out);
        ph_write(sent);
        if (sent <= 0) break;
        s->pending_pos += (uint32_t)sent;
        s->pending_count -= (uint32_t)sent;
        s->submitted += (uint32_t)sent;
        s->next += (int64_t)sent * s->speed;
    }
}

/* Leave the speed dial for 1x at the heard position (queued grains count). */
static int scrub_stop(scrub_t *s, const wav_stream_info_t *w, uint32_t *data_off,
                      uint32_t *played_frames, uint32_t *skip_frames,
                      uint32_t *buf_pos, uint32_t *buf_frames)
{
    uint32_t heard = scrub_heard(s, w->total_samples);
    aout_flush();
    s->speed = 0;
    *buf_pos = *buf_frames = 0u;
    if (player_seek_to_frame(w, heard, data_off, played_frames) < 0) {
        *played_frames = heard;
        *skip_frames   = 0u;
        return -1;
    }
    *skip_frames = (heard > *played_frames) ? (heard - *played_frames) : 0u;
    return 0;
}

static int player_pause_rewind(const wav_stream_info_t *winfo,
                               uint32_t *data_off,
                               uint32_t *played_frames,
                               uint32_t *buf_pos,
                               uint32_t *buf_frames,
                               uint32_t *skip_frames)
{
    uint32_t heard = player_heard_frames(*played_frames, *skip_frames);
    /* Freeze/drain output consumption BEFORE performing synchronous MP3 seek SD I/O */
    aout_flush();
    *buf_pos    = 0u;
    *buf_frames = 0u;
    if (player_seek_to_frame(winfo, (uint64_t)heard, data_off, played_frames) < 0) {
        *played_frames = heard;
        *skip_frames   = 0u;
        return -1;
    }
    *skip_frames = (heard > *played_frames) ? (heard - *played_frames) : 0u;
    return 0;
}

#if PLAYER_BT
/* Restart the output for this file at the heard position: the headset came (fallback -> headset) or went (Both ->
 * speaker), or a play press asked for the fallback. Paused or at the end the position is already the heard one (the
 * pause rewound it); the speed dial ends at its heard position. 0 = a new route runs (aout_route()), muted while
 * paused or at the end; -1 = output could not start; -2 = media I/O error during seek. */
static int player_reroute(const wav_stream_info_t *winfo, scrub_t *scrub, int paused, int eof_reached, uint8_t vol,
                          uint32_t *data_off, uint32_t *played_frames, uint32_t *skip_frames,
                          uint32_t *buf_pos, uint32_t *buf_frames)
{
    uint32_t next;
    if (!paused && !eof_reached && !scrub->speed && aout_keep_wired(&next)) {
        /* Link lost. The DAC continues consuming its own queue during the
         * handoff. The primary cursor may be seconds behind that queue. */
        *buf_pos = *buf_frames = 0u;
        if (next == winfo->total_samples) {
            *data_off = winfo->data_bytes;
            *played_frames = next;
        } else {
            player_seek_to_frame(winfo, next, data_off, played_frames);
        }
        *skip_frames = next - *played_frames;
        aout_set_volume(vol, 0x1FFu);
        return 0;
    }
    audio_pa_set(0);
    if (scrub->speed) {
        if (scrub_stop(scrub, winfo, data_off, played_frames, skip_frames, buf_pos, buf_frames) < 0) {
            aout_stop();
            return -2;
        }
    } else if (!paused && !eof_reached) {
        if (player_pause_rewind(winfo, data_off, played_frames, buf_pos, buf_frames, skip_frames) < 0) {
            aout_stop();
            return -2;
        }
    }
    aout_stop();
    aout_set_src_channels((uint8_t)winfo->channels);
    if (aout_start(winfo->sample_rate, vol) != 0) {
        return -1;
    }
    aout_set_mute(paused || eof_reached);
    return 0;
}

/* The DAC volume for a restart: wired jack if plugged now, else the speaker. */
static uint8_t player_dac_vol(const ui_model_t *m, int hp)
{
    uint8_t v = hp ? m->cfg.hp_vol : m->cfg.spk_vol;
    return (v > 31u) ? 18u : v;
}

/* Output Headphones, the wired jack plays with the headset (route BOTH, user request 2026-12-02): the DAC level for
 * the shared volume v (the headset's bt_vol, as output Both: one volume, VOL keys and the headset's own volume move
 * both). But the jack never goes above the level stored for wired headphones (hp_vol): a headset at 100 % would
 * otherwise take wired earphones to level 31 at the plug. The headset's level is not touched (nothing is lowered or
 * saved for it, review 2026-12-03): below hp_vol both follow v, above it the jack stays at hp_vol. */
static uint8_t player_jack_vol(const ui_model_t *m, uint8_t v)
{
    uint8_t cap = player_dac_vol(m, 1);
    return (aout_get_mode() == AOUT_MODE_HEADPHONES && aout_route() == AOUT_ROUTE_BOTH && v > cap) ? cap : v;
}

/* A headset file goes on without the headset (Both: the speaker side, Headphones: the jack alone): the DAC volume.
 * Headphones keeps the shared volume the jack was playing at (never above hp_vol, so no jump up); Both takes the jack /
 * speaker volume as before. */
static uint8_t player_kept_dac_vol(const ui_model_t *m, uint8_t volume)
{
    if (aout_get_mode() == AOUT_MODE_HEADPHONES) {
        uint8_t cap = player_dac_vol(m, 1);
        return (volume < cap) ? volume : cap;
    }
    return player_dac_vol(m, keys_read_hp_detect());
}

/* The DAC volume for a restart that output Headphones routes by the debounced jack (hp_in, which audio_out holds
 * through aout_set_jack): with the jack in, that DAC is the wired jack's, so it starts at the wired level whatever a raw
 * read says now (a contact glitch to 0 would start the jack at spk_vol). Otherwise, and in modes Speaker and Both, a
 * fresh read as before. */
static uint8_t player_restart_vol(const ui_model_t *m, int hp_in)
{
    if (aout_get_mode() == AOUT_MODE_HEADPHONES && hp_in) {
        return player_dac_vol(m, 1);
    }
    return player_dac_vol(m, keys_read_hp_detect());
}

/* After player_reroute(): the per-route state of the loop. The jack is read again (a fresh read, not an edge; audio_out
 * gets it too), so the fallback goes to the jack when something is plugged, else to the speaker. Output Headphones, a
 * route that carries the jack (the jack alone, or beside the headset) was chosen by the debounced jack (hp_in, held by
 * audio_out through aout_set_jack): that state stays and its debounce runs on. A raw 0 now is a contact glitch (a fresh
 * read would start the jack alone at spk_vol, or drop it beside the headset), or an unplug the debounce reports 30 ms
 * later (the jack then pauses or drops as on any unplug). The caller fills hp_in / hp_cand / hp_cand_since with the
 * loop's debounce state. */
typedef struct {
    int      bt_only, bt_route, abs_on, hp_in, hp_cand;
    uint32_t hp_cand_since;
    uint8_t  volume;
} player_route_vars_t;

static void player_route_vars(player_route_vars_t *v, const ui_model_t *m, uint32_t now)
{
    v->bt_only       = aout_route() == AOUT_ROUTE_BT;
    v->bt_route      = aout_is_bt();
    if (!(aout_get_mode() == AOUT_MODE_HEADPHONES && v->hp_in &&
          (aout_jack_only() || aout_route() == AOUT_ROUTE_BOTH))) {
        v->hp_in         = keys_read_hp_detect();
        v->hp_cand       = v->hp_in;
        v->hp_cand_since = now;
    }
    aout_set_jack(v->hp_in);
    if (v->bt_route) {
        bt_hp_player_begin();                    /* keys / headset events from before the switch do not apply */
        v->volume = bt_hp_vol31();
        v->abs_on = bt_hp_abs_vol();
    } else {
        v->volume = player_dac_vol(m, v->hp_in);
        v->abs_on = 0;
    }
    PLAYER_SET_VOL(v->volume);
}
#endif

#if PLAYER_BT
/* openfw_player_fallback_reason(): the toast for the next file that starts on the fallback output (-1: "No headset:
 * speaker"); taken by that player entry. */
static int s_fallback_reason = -1;

void openfw_player_fallback_reason(int bt_str_id)
{
    s_fallback_reason = bt_str_id;
}
#endif

static cwx_stream_t g_player_cwx;
static uint8_t s_player_audio_started  = 0u;
static uint8_t s_player_pos_calibrated = 1u;
static uint8_t s_player_last_user_exit = 0u;

static struct {
    wav_stream_info_t *winfo;
    uint32_t          *dur_ms;
    uint32_t          *played_frames;
    const uint32_t    *data_off;
    const uint32_t    *skip_frames;
    const uint32_t    *buf_pos;
    const uint32_t    *buf_frames;
    scrub_t           *scrub;
    const int         *eof_reached;
    uint32_t           last_cal_sec;
    uint32_t           save_wait_ms;
    uint8_t            save_waiting;
    uint8_t            active;
} s_live_cal;

int openfw_player_audio_started(void)
{
    return (int)s_player_audio_started;
}

int openfw_player_save_ready(uint8_t play_state)
{
    /* A first successful write can leave just a fraction of a packet in
     * the ring, especially when starting AAC on an already running link.
     * Give the decoder time to build a reserve before touching the card.
     * Small rings, short tracks and a slow producer must still make progress. */
    if (s_live_cal.active && !play_state) {
        const wav_stream_info_t *w = s_live_cal.winfo;
        uint32_t now = millis();
        if (!s_live_cal.save_waiting) {
            s_live_cal.save_wait_ms = now;
            s_live_cal.save_waiting = 1u;
        }
        uint32_t elapsed = now - s_live_cal.save_wait_ms;
        if (elapsed < PLAYER_SAVE_DEADLINE_MS && !player_storage_ready(w, 1, elapsed))
            return 0;
    }
    s_live_cal.save_waiting = 0u;
    return 1;
}

int openfw_player_pos_calibrated(void)
{
    if (s_live_cal.active && s_live_cal.winfo &&
        s_live_cal.winfo->format_tag == PLAYER_FMT_MP3 && g_mp3_rt.cur_epoch != 0u) {
        return 0;
    }
    return (int)s_player_pos_calibrated;
}

static void player_resolve_exit_or_poweroff_pos(ui_model_t *m, wav_stream_info_t *winfo, uint32_t *dur_ms,
                                                uint32_t data_off, uint32_t *played_frames, uint32_t skip_frames,
                                                uint32_t unsub_frames, scrub_t *scrub, int *eof_reached)
{
    if (winfo->format_tag == PLAYER_FMT_MP3 && g_mp3_rt.cur_epoch != 0u && !g_mp3_rt.io_err) {
        audio_pa_set(0);
        aout_set_mute(1);
        if (scrub->speed) {
            uint32_t heard            = scrub_heard(scrub, winfo->total_samples);
            uint32_t true_origin_fidx = 0u;
            if (player_mp3_catchup_index(winfo, m, dur_ms, g_mp3_rt.epoch_origin_off,
                                         (uint32_t *)0, 0u, UINT32_MAX, &true_origin_fidx) > 0) {
                uint32_t heard_fidx = mp3_net_to_fidx(heard);
                uint32_t f_start    = mp3_fidx_net_start(heard_fidx);
                uint32_t intra      = (heard > f_start) ? (heard - f_start) : 0u;
                int64_t  delta_f    = (int64_t)true_origin_fidx - (int64_t)g_mp3_rt.epoch_origin_fidx;
                int64_t  tf64       = (int64_t)heard_fidx + delta_f;
                uint32_t true_fidx  = (tf64 > 0) ? (uint32_t)tf64 : 0u;
                uint64_t true_heard = (uint64_t)mp3_fidx_net_start(true_fidx) + (uint64_t)intra;
                if (true_heard > (uint64_t)winfo->total_samples) {
                    true_heard = (uint64_t)winfo->total_samples;
                }
                scrub->next         = (int64_t)true_heard;
                scrub->cont         = (int64_t)true_heard;
                scrub->seg_n        = 0u;
                g_mp3_rt.cur_epoch  = 0u;
            }
        } else {
            uint32_t pre_queued = aout_queued_frames();
            if (player_mp3_catchup_index(winfo, m, dur_ms, data_off, played_frames,
                                         unsub_frames, UINT32_MAX, (uint32_t *)0) > 0) {
                uint32_t post_queued = aout_queued_frames();
                if (pre_queued > post_queued) {
                    uint32_t drained = pre_queued - post_queued;
                    *played_frames = (*played_frames > drained) ? (*played_frames - drained) : 0u;
                }
            }
        }
    }
    s_player_pos_calibrated = (winfo->format_tag != PLAYER_FMT_MP3 || g_mp3_rt.cur_epoch == 0u) ? 1u : 0u;
    if (scrub->speed) {
        uint32_t heard = scrub_heard(scrub, winfo->total_samples);
        if (s_player_pos_calibrated) {
            m->play_pos_sec         = frames_to_ms(heard, winfo->sample_rate) / 1000u;
            s_live_cal.last_cal_sec = m->play_pos_sec;
        } else {
            m->play_pos_sec = s_live_cal.last_cal_sec;
        }
        if (eof_reached) {
            *eof_reached = (!scrub->read_error && s_player_pos_calibrated && heard == winfo->total_samples);
        }
    } else {
        uint32_t heard = player_heard_frames(*played_frames, skip_frames);
        if (s_player_pos_calibrated) {
            m->play_pos_sec         = frames_to_ms(heard, winfo->sample_rate) / 1000u;
            s_live_cal.last_cal_sec = m->play_pos_sec;
        } else {
            m->play_pos_sec = s_live_cal.last_cal_sec;
        }
    }
}

int openfw_player_calibrate_pos_now(ui_model_t *m)
{
    if (!s_live_cal.active || !s_player_audio_started || !m) {
        return (int)s_player_pos_calibrated;
    }
    int dummy_eof = *s_live_cal.eof_reached;
    player_resolve_exit_or_poweroff_pos(m, s_live_cal.winfo, s_live_cal.dur_ms,
                                        *s_live_cal.data_off, s_live_cal.played_frames,
                                        *s_live_cal.skip_frames,
                                        (*s_live_cal.buf_frames >= *s_live_cal.buf_pos)
                                            ? (*s_live_cal.buf_frames - *s_live_cal.buf_pos) : 0u,
                                        s_live_cal.scrub, &dummy_eof);
    m->play_file.resume_sec = (*s_live_cal.eof_reached) ? 0u : m->play_pos_sec;
    return (int)s_player_pos_calibrated;
}

int openfw_player_last_user_exit(void)
{
    return (int)s_player_last_user_exit;
}

static inline uint32_t player_toast_deadline(uint32_t now, uint32_t ms)
{
    uint32_t d = now + ms;
    return d ? d : 1u;
}

/* Resolve PLAYER_ACT_TRACK_PREV / PLAYER_ACT_TRACK_NEXT into either an in-file seek
 * (returns 1 and sets *out_target; unpauses at target) or a file transition (returns 0
 * and sets *out_file_dir to -1 or +1). Shared by the BT dead-route guard and action dispatch. */
static int player_resolve_track_skip(player_action_t act, const wav_stream_info_t *winfo,
                                     int eof_reached, uint32_t heard_now,
                                     uint32_t *out_target, int *out_file_dir)
{
    int has_m4a_chaps = (winfo->format_tag == PLAYER_FMT_M4A && g_m4a_ws.demux.chap_cnt > 1u) ? 1 : 0;
    *out_target   = 0u;
    *out_file_dir = 0;
    if (act == PLAYER_ACT_TRACK_PREV) {
        if (has_m4a_chaps) {
            uint8_t  cur_ch   = m4a_chapter_for_sample(&g_m4a_ws.demux, heard_now);
            uint32_t ch_start = g_m4a_ws.demux.chap_starts[cur_ch];
            uint32_t into_sec = frames_to_ms((heard_now > ch_start) ? (heard_now - ch_start) : 0u,
                                             winfo->sample_rate) / 1000u;
            if (into_sec >= 3u) {
                *out_target = ch_start;
                return 1;
            }
            if (cur_ch > 0u) {
                *out_target = g_m4a_ws.demux.chap_starts[cur_ch - 1u];
                return 1;
            }
            *out_file_dir = -1;
            return 0;
        }
        if (frames_to_ms(heard_now, winfo->sample_rate) / 1000u >= 3u) {
            *out_target = 0u;
            return 1;
        }
        *out_file_dir = -1;
        return 0;
    }
    if (has_m4a_chaps && !eof_reached) {
        uint8_t cur_ch = m4a_chapter_for_sample(&g_m4a_ws.demux, heard_now);
        if ((uint32_t)cur_ch + 1u < (uint32_t)g_m4a_ws.demux.chap_cnt) {
            *out_target = g_m4a_ws.demux.chap_starts[cur_ch + 1u];
            return 1;
        }
    }
    *out_file_dir = 1;
    return 0;
}

__attribute__((weak)) int keys_take_resync(key_id_t *out_held)
{
    if (out_held) {
        *out_held = KEY_NONE;
    }
    return 0;
}

__attribute__((weak)) int recorder_is_active(void)
{
    return 0;
}

/* This scan runs on every decoded sample between the decoder and the
 * headset queue. Keep it off uncached flash along with the decoder. */
static OPENFW_UI_FASTFUNC __attribute__((noinline)) void player_pcm_peaks(
    const int16_t *pcm_buf, uint32_t start_pos, uint32_t decoded_frames,
    uint16_t channels, uint8_t *peak_l_pct, uint8_t *peak_r_pct)
{
    int32_t pl = 0, pr = 0;
    if (channels == 1u) {
        for (uint32_t i = start_pos; i < decoded_frames; i++) {
            int16_t s = pcm_buf[i];
            int32_t a = (s < 0) ? -(int32_t)s : (int32_t)s;
            if (a > pl) pl = a;
        }
        pr = pl;
    } else {
        for (uint32_t i = start_pos; i < decoded_frames; i++) {
            int16_t l = pcm_buf[i * 2u + 0u];
            int16_t r = pcm_buf[i * 2u + 1u];
            int32_t al = (l < 0) ? -(int32_t)l : (int32_t)l;
            int32_t ar = (r < 0) ? -(int32_t)r : (int32_t)r;
            if (al > pl) pl = al;
            if (ar > pr) pr = ar;
        }
    }
    *peak_l_pct = (uint8_t)((pl * 100) / 32767);
    *peak_r_pct = (uint8_t)((pr * 100) / 32767);
}

int openfw_play_file_ui(exfat_vol_t *vol, const char *dir_path, const char *wav_name,
                        ui_model_t *m)
{
    s_player_audio_started  = 0u;
    s_player_pos_calibrated = 1u;
    s_player_last_user_exit = 0u;
    s_live_cal.active       = 0u;
#if PLAYER_BT
    int fallback_reason = s_fallback_reason;        /* one file only: an autoplay next file says "speaker" again */
    s_fallback_reason = -1;
#endif
    uint32_t init_resume_sec = m ? m->play_file.resume_sec : 0u;
    s_live_cal.last_cal_sec  = init_resume_sec;
    if (m) {
        m->play_state            = 0u;
        m->play_file.filename[0] = '\0';
        m->play_file.resume_sec  = 0u;
    }
    if (!vol || !wav_name || wav_name[0] == '\0' || recorder_is_active()) {
        return 0;
    }

#if (defined(__arm__) && !defined(OPENFW_HOST_MMIO)) || defined(OPENFW_HOST_MODE_SCRATCH)
    /* Aligned bulk clears use the SRAM word loop on ARM. A volatile byte
     * loop here otherwise fetches from flash once per byte on every skip. */
    /* The wired cache starts empty and every entry is filled before use. */
    __builtin_memset(&g_openfw_mode_scratch.player, 0, __builtin_offsetof(openfw_mode_scratch_t, player.wired_pcm));
#endif

    player_keys_t keys;
    player_keys_init(&keys, keys_flush_events(), millis());

    ui_model_t local_m;
    if (!m) {
        for (uint32_t i = 0u; i < sizeof(local_m); i++) {
            ((uint8_t *)&local_m)[i] = 0u;
        }
        ui_settings_defaults(&local_m.cfg);
        m = &local_m;
    }
    m->play_state            = 0u;
    m->play_file.filename[0] = '\0';
    m->play_file.resume_sec  = 0u;

    char wav_path[OPENFW_MENU_DIR_CAP + EXFAT_MAX_NAME];
    build_path(wav_path, (int)sizeof(wav_path), dir_path, wav_name);

    exfat_entry_t wav_ent;
    if (exfat_find_path(vol, wav_path, &wav_ent) != 0 || wav_ent.is_dir || wav_ent.size < 16u) {
        return 0;
    }

    /* Fast path: parse standard WAV headers within the first 512 B sector
     * (falling back to 4096 B chunk scan), or probe as an MPEG-1/2/2.5 MP3 stream. */
    g_wav_sec_valid = 0u;
    for (uint32_t z = 0u; z < sizeof(g_mp3_rt); z++) {
        ((uint8_t *)&g_mp3_rt)[z] = 0u;
    }
    wav_stream_info_t winfo;
    int wav_ok = 0;
    if (wav_ent.size >= 44u) {
        uint32_t hdr_read = 0u;
        uint32_t hdr_want = (wav_ent.size > 512u) ? 512u : (uint32_t)wav_ent.size;
        if (exfat_read_file(vol, &wav_ent, 0u, g_file_buf, hdr_want, &hdr_read) != 0 || hdr_read < 44u) {
            return 0;
        }
        if (hdr_read >= 512u || hdr_read == wav_ent.size) {
            uint32_t seed = (hdr_read >= 512u) ? 512u : hdr_read;
            for (uint32_t i = 0u; i < seed; i++) {
                g_wav_sec_buf[i] = g_file_buf[i];
            }
            g_wav_sec_off   = 0ull;
            g_wav_sec_valid = seed;
        }
        if (wav_parse_stream(g_file_buf, hdr_read, &winfo) == 0) {
            wav_ok = 1;
        } else if (wav_ent.size > 512u &&
                   g_file_buf[0] == 'R' && g_file_buf[1] == 'I' &&
                   g_file_buf[2] == 'F' && g_file_buf[3] == 'F') {
            uint32_t scan_want = (wav_ent.size > sizeof(g_file_buf))
                               ? (uint32_t)sizeof(g_file_buf)
                               : (uint32_t)wav_ent.size;
            if (exfat_read_file(vol, &wav_ent, 0u, g_file_buf, scan_want, &hdr_read) == 0 &&
                wav_parse_stream(g_file_buf, hdr_read, &winfo) == 0) {
                wav_ok = 1;
            }
        }
    }

    if (wav_ok) {
        if (winfo.block_align == 0u || winfo.block_align > sizeof(g_file_buf)) {
            return 0;
        }
        if ((uint64_t)winfo.data_offset > wav_ent.size) {
            return 0;
        }
        if (winfo.format_tag == WAV_FMT_IMA_ADPCM) {
            uint32_t dec_cap = (uint32_t)(sizeof(g_dec_pcm) / sizeof(g_dec_pcm[0])) / (uint32_t)winfo.channels;
            uint32_t hdr_bytes = (uint32_t)winfo.channels * 4u;
            uint32_t blk_frames = 1u + ((uint32_t)(winfo.block_align - hdr_bytes) * 2u) / (uint32_t)winfo.channels;
            if (blk_frames > dec_cap) {
                return 0;
            }
        }

        /* Clamp data_bytes and total_samples to actual file/data bounds so truncated or overstated headers
         * never seek or read past real audio data. */
        uint64_t avail_bytes = wav_ent.size - (uint64_t)winfo.data_offset;
        if ((uint64_t)winfo.data_bytes > avail_bytes) {
            winfo.data_bytes = (avail_bytes > 0xFFFFFFFFull) ? 0xFFFFFFFFu : (uint32_t)avail_bytes;
        }
        {
            uint64_t max_samples;
            if (winfo.format_tag == WAV_FMT_PCM) {
                max_samples = (uint64_t)(winfo.data_bytes / winfo.block_align);
            } else {
                uint32_t full_blocks = winfo.data_bytes / winfo.block_align;
                uint32_t rem         = winfo.data_bytes % winfo.block_align;
                uint32_t hdr_bytes   = (uint32_t)winfo.channels * 4u;
                uint32_t tail        = (rem >= hdr_bytes)
                                     ? (((rem - hdr_bytes) * 2u) / (uint32_t)winfo.channels + 1u)
                                     : 0u;
                max_samples = (uint64_t)full_blocks * (uint64_t)winfo.samples_per_block + (uint64_t)tail;
            }
            if ((uint64_t)winfo.total_samples > max_samples) {
                winfo.total_samples = (max_samples > 0xFFFFFFFFull) ? 0xFFFFFFFFu : (uint32_t)max_samples;
                winfo.duration_ms = frames_to_ms(winfo.total_samples, winfo.sample_rate);
            }
        }
        if (winfo.total_samples == 0u || winfo.data_bytes == 0u ||
            (winfo.format_tag == WAV_FMT_PCM && winfo.data_bytes < (uint32_t)winfo.block_align) ||
            (winfo.format_tag == WAV_FMT_IMA_ADPCM &&
             (winfo.data_bytes < (uint32_t)winfo.channels * 4u ||
              (winfo.data_bytes < (uint32_t)winfo.block_align && winfo.channels == 2u &&
               ((winfo.data_bytes - 8u) & 7u) != 0u)))) {
            return 0;
        }
    } else {
        int m4a_ok = 0;
#if (defined(__arm__) && !defined(OPENFW_HOST_MMIO)) || defined(OPENFW_HOST_MODE_SCRATCH)
        __builtin_memset(&g_openfw_mode_scratch.m4a, 0, sizeof(g_openfw_mode_scratch.m4a));
#else
        for (uint32_t zi = 0u; zi < (uint32_t)sizeof(g_m4a_ws); zi++) {
            ((uint8_t *)&g_m4a_ws)[zi] = 0u;
        }
#endif
        g_m4a_rt = (player_m4a_rt_t){ .vol = vol, .ent = &wav_ent };
        if (m4a_probe_stream(player_m4a_read_cb, &g_m4a_rt, wav_ent.size,
                             g_m4a_ws.mid.io.in_buf, 512u, &g_m4a_rt.info) == 0 &&
            m4a_demux_init(&g_m4a_ws.demux, &g_m4a_rt.info, player_m4a_read_cb, &g_m4a_rt,
                           g_m4a_ws.mid.io.in_buf, (uint32_t)sizeof(g_m4a_ws.mid.io.in_buf)) == 0) {
            m4a_aac_dec_init(&g_m4a_ws.dec, &g_m4a_rt.info);
            winfo = (wav_stream_info_t){
                .format_tag        = PLAYER_FMT_M4A,
                .channels          = g_m4a_rt.info.channels,
                .sample_rate       = g_m4a_rt.info.sample_rate,
                .bits_per_sample   = 16u,
                .block_align       = 1u,
                .samples_per_block = g_m4a_rt.info.samples_per_frame,
                .data_offset       = 0u,
                .data_bytes        = g_m4a_rt.info.file_size,
                .total_samples     = g_m4a_rt.info.total_samples,
                .duration_ms       = g_m4a_rt.info.duration_ms,
            };
            if (winfo.total_samples == 0u || winfo.data_bytes == 0u) {
                return 0;
            }
            m4a_ok = 1;
        }
        if (!m4a_ok) {
#if (defined(__arm__) && !defined(OPENFW_HOST_MMIO)) || defined(OPENFW_HOST_MODE_SCRATCH)
            __builtin_memset(&g_openfw_mode_scratch.mp3, 0, sizeof(g_openfw_mode_scratch.mp3));
#endif
            g_mp3_rt.vol = vol;
            g_mp3_rt.ent = &wav_ent;
            if (mp3_probe_stream(player_mp3_probe_read_cb, &g_mp3_rt, wav_ent.size,
                                 g_mp3_in_buf, (uint32_t)sizeof(g_mp3_in_buf), &g_mp3_rt.info) != 0) {
                return 0;
            }
            player_mp3_index_init();
            mp3_dec_init(&g_mp3_dec);
            for (unsigned b = 0u; b < 4u; b++) g_mp3_dec.header[b] = g_mp3_rt.info.mpeg_hdr[b];
            winfo = (wav_stream_info_t){
                .format_tag        = PLAYER_FMT_MP3,
                .channels          = g_mp3_rt.info.channels,
                .sample_rate       = g_mp3_rt.info.sample_rate,
                .bits_per_sample   = 16u,
                .block_align       = 1u,
                .samples_per_block = g_mp3_rt.info.samples_per_frame,
                .data_offset       = g_mp3_rt.info.audio_offset,
                .data_bytes        = g_mp3_rt.info.audio_bytes,
                .total_samples     = g_mp3_rt.info.total_samples,
                .duration_ms       = g_mp3_rt.info.duration_ms,
            };
            if (winfo.total_samples == 0u || winfo.data_bytes == 0u) {
                return 0;
            }
        }
    }

    /* Optional companion Cassini timed-word sidecar (.cwx) */
    int has_cwx = 0;
    m->tr_page = 0;
    m->tr_active_slot = -1;
    m->tr_top_line_id = -1;
    m->tr_speaker_name[0] = '\0';
    g_prepared = 0;
    for (unsigned i = 0; i < CWX_TR_VIEW_LINES; i++) m->tr_lines[i].line_id = -1;
    exfat_entry_t cwx_ent;
    exfat_cwx_io_t cwx_io = { .vol = vol, .ent = &cwx_ent };
    char cwx_path[OPENFW_MENU_DIR_CAP + EXFAT_MAX_NAME];
    if (make_cwx_path(cwx_path, (int)sizeof(cwx_path), dir_path, wav_name) == 0 &&
        exfat_find_path(vol, cwx_path, &cwx_ent) == 0 && !cwx_ent.is_dir &&
        cwx_ent.size <= 0xFFFFFFFFu &&
        cwx_open(&g_player_cwx, exfat_cwx_read_cb, &cwx_io, (uint32_t)cwx_ent.size) == 0) {
        has_cwx = (g_player_cwx.word_count == 0u) ? 2 : 1;
        if (has_cwx == 1) {
            g_prepared = cwr_open(&g_tr_pager.prepared, &g_player_cwx);
            if (!g_prepared) cwx_tr_pager_init(&g_tr_pager.native, &g_player_cwx, CWX_TR_MAX_LINE_W);
        }
    }

    int hp_in = keys_read_hp_detect();
    uint8_t volume = hp_in ? m->cfg.hp_vol : m->cfg.spk_vol;
    if (volume > 31u) {
        volume = 18u;
    }
#if PLAYER_BT
    /* The headset ring keeps the source channel count (docs/BT_A2DP_DESIGN.md §3.1 "Mono"): a mono file fills a mono
     * ring (8192 frames = 512 ms at 16 kHz instead of 256 ms stereo) and the BTC tick resamples one channel, not two.
     * Silicon 2026-11-25: with the stereo ring a 16 kHz mono file starved the headset (pads 5-17 per second). */
    aout_set_src_channels((uint8_t)winfo.channels);
    aout_set_jack(hp_in);   /* output Headphones: a plugged jack plays with the headset (or alone without one) */
#endif
    if (aout_start(winfo.sample_rate, volume) != 0) {
#if PLAYER_BT
        if (aout_get_mode() == AOUT_MODE_HEADPHONES) {
            str_copy_cap(m->toast_msg, (int)sizeof(m->toast_msg), ui_tr_bt_lang(m->cfg.lang, UI_BT_STR_HP_NOT_CONNECTED));
            m->toast_col = UI_COL_AMBER;
        }
#endif
        return 0;
    }
    /* Re-sample PB11 after codec analog bias is enabled by audio_dac_start() (via aout_start) */
    int hp_post = keys_read_hp_detect();
    if (hp_post != hp_in) {
        hp_in  = hp_post;
        volume = hp_in ? m->cfg.hp_vol : m->cfg.spk_vol;
        if (volume > 31u) {
            volume = 18u;
        }
        aout_set_volume(volume, 0x1FFu);
#if PLAYER_BT
        aout_set_jack(hp_in);   /* the route follows on the first pass (aout_jack_follow / the jack-only check) */
#endif
    }
#if PLAYER_BT
    int bt_only = aout_route() == AOUT_ROUTE_BT;   /* the headset alone: jack edges change nothing (R-14) */
    int bt_route = aout_is_bt();                    /* the session can stop under us (BT off, fault) */
    int lowbatt_stop = 0;                           /* this loop stopped headphones mode at low battery */
    int abs_on = 0;                                 /* absolute volume in effect when the gain was last set */
    uint8_t bt_seen  = 0xFFu;                       /* the headset's bt_vol (bt_hp_vol31) the loop last acted on */
    uint8_t sent_vol = 0xFFu;                       /* level the last VOL key sent to the headset; 0xFF: none */
    uint32_t sent_ms = 0u;                          /* when it was sent, until the first report after it; else 0 */
    int bt_move_block = 0;                          /* a move to the ready headset did not reach it: wait for the
                                                     * next time the stream becomes ready */
    int jack_block = 0;                             /* output Headphones: the jack could not join the headset file:
                                                     * wait for the next jack edge or route change */
    /* output Both with no headset stream, or Headphones on the fallback a play press allowed: the jack / speaker
     * plays alone; say so (user report 2026-11-25) */
    int spk_only_toast = aout_bt_missing();
    if (aout_is_bt()) {
        bt_hp_player_begin();                       /* keys / headset events from before this file do not apply */
        volume  = bt_hp_vol31();
        bt_seen = volume;
        abs_on  = bt_hp_abs_vol();
        PLAYER_SET_VOL(volume);
    }
#endif
    /* Route audio to built-in speaker PA (PB30) when no 3.5 mm jack is inserted */
    PA_SET(!hp_in);

    /* Panel is already configured for 160x80 landscape at boot; avoid touching LCDC
     * directly from CPU0 while CPU1 owns the display controller. */

    uint32_t wav_dur_ms = winfo.duration_ms;
    uint32_t dur_ms = (wav_dur_ms > 0u) ? wav_dur_ms
                    : ((has_cwx && g_player_cwx.duration_ms > 0u) ? g_player_cwx.duration_ms : 0u);
    str_copy_cap(m->play_file.filename, (int)sizeof(m->play_file.filename), wav_name);
    m->play_file.duration_sec   = (wav_dur_ms + 500u) / 1000u;
    m->play_file.duration_known = (winfo.format_tag == PLAYER_FMT_MP3) ? g_mp3_rt.info.duration_exact : 1u;
    m->play_file.has_transcript = (uint8_t)has_cwx;
    m->play_file.channels       = (uint8_t)winfo.channels;
    m->play_file.wav_probed     = 1u;
    m->play_has_transcript      = has_cwx;
    player_keys_set_mode(&keys, (m->player_track_first || m->cfg.skip_mode == UI_SKIP_TRACK) ? 1u : 0u,
                         has_cwx != 0);
    m->play_vol_hi              = 0u;
    m->play_text_hold           = 0u;
    m->play_jump                = 0;
#if PLAYER_BT
    m->play_bt_audio            = aout_is_bt() ? 1u : 0u;
    m->play_bt_vol              = volume;
#else
    m->play_bt_audio            = 0u;
    m->play_bt_vol              = 0u;
#endif
    m->play_vu_l                = 0u;
    m->play_vu_r                = 0u;
    /* Live position for a power-off mid-track (refreshed on every UI tick) */
    m->play_file.resume_sec     = init_resume_sec;
    m->play_pos_sec             = m->play_file.resume_sec;
    m->play_state               = 0u;

    uint32_t data_off      = 0u;
    uint32_t played_frames = 0u;
    uint32_t skip_frames   = 0u;
    if (m->play_file.resume_sec > 0u && winfo.sample_rate > 0u) {
        uint64_t target = (uint64_t)m->play_file.resume_sec * (uint64_t)winfo.sample_rate;
        if (winfo.format_tag == PLAYER_FMT_MP3 && !g_mp3_rt.info.duration_exact &&
            target < (uint64_t)MP3_MAX_TOTAL_SAMPLES) {
            /* Walk verified frame progression from byte 0 before seeking so bookmarks (both below and above any
             * 64-frame prefix estimate) land at their exact physical frame rather than a skewed proportional offset. */
            if (player_mp3_extend_est_if_needed(&winfo, m, &dur_ms, target, 1) < 0) {
                PA_SET(0);
                aout_stop();
                PLAYER_PLAY_STATE(BT_HP_PLAY_STOPPED);
                m->play_file.filename[0] = '\0';
                m->play_file.resume_sec  = init_resume_sec;
                return 0;
            }
        }
        if (target < (uint64_t)winfo.total_samples) {
            if (player_seek_to_frame(&winfo, target, &data_off, &played_frames) < 0) {
                PA_SET(0);
                aout_stop();
                PLAYER_PLAY_STATE(BT_HP_PLAY_STOPPED);
                m->play_file.filename[0] = '\0';
                m->play_file.resume_sec  = init_resume_sec;
                return 0;
            }
            skip_frames = (target > (uint64_t)played_frames) ? (uint32_t)(target - (uint64_t)played_frames) : 0u;
        } else {
            m->play_file.resume_sec = 0u;
            m->play_pos_sec         = 0u;
        }
    }
    int16_t *wav_pcm = winfo.format_tag == WAV_FMT_PCM ? (int16_t *)(void *)g_file_buf : g_dec_pcm;
    const int16_t *pcm_buf = (winfo.format_tag == PLAYER_FMT_MP3)
                           ? g_mp3_dec_pcm
                           : ((winfo.format_tag == PLAYER_FMT_M4A) ? g_m4a_ws.dec_pcm : wav_pcm);
#if PLAYER_BT
    wired_wav_t wired = { .vol = vol, .file = &wav_ent, .w = &winfo, .primary = pcm_buf };
#endif
    int16_t *tx_buf        = (winfo.format_tag == PLAYER_FMT_MP3)
                           ? g_mp3_mono_tx
                           : ((winfo.format_tag == PLAYER_FMT_M4A) ? g_m4a_ws.mid.io.u.mono_tx : g_mono_tx);
    uint32_t tx_cap_frames = (winfo.format_tag == PLAYER_FMT_MP3)
                           ? PLAYER_MP3_TX_FRAMES
                           : ((winfo.format_tag == PLAYER_FMT_M4A) ? PLAYER_M4A_TX_FRAMES : PLAYER_DAC_CHUNK_FRAMES);
    if (winfo.format_tag == PLAYER_FMT_M4A && !m->play_is_shuffle &&
        m->play_item_total <= 1u && m->play_ctx_tag[0] == '\0' &&
        g_m4a_ws.demux.chap_cnt > 1u) {
        g_m4a_rt.own_ctx_tag   = 1u;
        g_m4a_rt.last_chap_idx = 0xFFu;
        (void)player_m4a_sync_chapter_tag(m, played_frames + skip_frames);
    }
    uint32_t buf_pos       = 0u;
    uint32_t buf_frames    = 0u;
    uint8_t  peak_l_pct    = 0u;
    uint8_t  peak_r_pct    = 0u;
    scrub_t  scrub         = {0};
    int      paused        = 0;
    int      eof_reached   = 0;
    s_live_cal.winfo         = &winfo;
    s_live_cal.dur_ms        = &dur_ms;
    s_live_cal.played_frames = &played_frames;
    s_live_cal.data_off      = &data_off;
    s_live_cal.skip_frames   = &skip_frames;
    s_live_cal.buf_pos       = &buf_pos;
    s_live_cal.buf_frames    = &buf_frames;
    s_live_cal.scrub         = &scrub;
    s_live_cal.eof_reached   = &eof_reached;
    s_live_cal.last_cal_sec  = m->play_pos_sec;
    s_live_cal.save_waiting  = 0u;
    s_live_cal.active        = 1u;
    uint32_t telemetry_ms    = millis() - 1000u;
    uint32_t last_ui_ms      = 0u;
    uint32_t last_tr_poll_ms = 0u;
    uint32_t last_anim_ms    = 0u;
    uint32_t last_tr_sig     = 0u;
    uint32_t last_vol_ms     = 0u;
    uint32_t last_jump_ms    = 0u;   /* 0: no jump to show */
    int8_t   jump_dir        = 0;
    uint32_t last_text_ms    = 0u;   /* when the text that follows the position was last redrawn */
    uint32_t toast_until     = 0u;
#if PLAYER_BT
    if (spk_only_toast) {
        /* the reason main.c's connect attempt gave (for one the user must act on: "Pair headset again"), else the
         * plain "No headset: speaker"; output Headphones on the jack alone (no press behind it, so no connect
         * attempt either): "Headset not connected" */
        str_copy_cap(m->toast_msg, (int)sizeof(m->toast_msg),
                     ui_tr_bt_lang(m->cfg.lang, aout_jack_only()      ? UI_BT_STR_HP_NOT_CONNECTED
                                                : fallback_reason >= 0 ? (ui_bt_str_id_t)fallback_reason
                                                                       : UI_BT_STR_HP_SPK_ONLY));
        m->toast_col = UI_COL_AMBER;
        toast_until  = player_toast_deadline(millis(), 2000u);
    }
#endif
    int      hp_cand          = hp_in;
    uint32_t hp_cand_since    = millis();
    int      prev_show_player = 1;
    int      prev_blind       = 0;
    int      ui_dirty            = 1;
    int      ret_code            = 0;
    int      any_audio_decoded   = 0;
    int      any_audio_submitted = 0;
    uint32_t seek_stop_at        = 0u;
    uint8_t  seek_stop_pending   = 0u;
    uint8_t  ok_from_scrub       = 0u;


    while (1) {
        wdt_feed();
        if (keys_read_rec_switch()) {
            ret_code = PLAYER_RC_RECORD;
            s_player_last_user_exit = 1u;
            break;
        }

        uint32_t now = millis();
        int show_player = ui_poll_power_button(UI_SCR_PLAYER, m, now);
        if (show_player && !prev_show_player) {
            ui_dirty     = 1;
            last_text_ms = now - UI_CALM_TEXT_MS;   /* the display is back: its text is due, also at 16x and faster */
        }
        prev_show_player = show_player;
        if (toast_until != 0u && (int32_t)(now - toast_until) >= 0) {
            toast_until     = 0u;
            m->toast_msg[0] = '\0';
            ui_dirty        = 1;
        }
        player_action_t act = PLAYER_ACT_NONE;
        uint32_t act_t_ms = now;
        /* one action a pass, so the gestures see the dial as the last action left it */
        player_keys_set_dial(&keys, (scrub.speed && scrub.target != 1) ? 1u : 0u);
        if (seek_stop_pending && (uint32_t)(now - seek_stop_at) > 120u) {
            seek_stop_pending = 0u;
        }
        /* Pocket lock. With the display off, VOL+/- and OK still act (volume, play/pause) and the display stays
         * off; LEFT, RIGHT and BACK are ignored until the POWER key wakes it. During the power-off hold no key
         * acts. A key held while the display goes off or comes back on is ignored until it is released. */
        int blind = !show_player && ui_screen_is_off();
        if (blind != prev_blind || (!show_player && !blind)) {
            if (keys.track_first && scrub.speed && scrub.target != 1) {
                scrub_set_speed(&scrub, 1);
                ui_dirty = 1;
            }
            seek_stop_pending = 0u;
            ok_from_scrub     = 0u;
            key_id_t held_now = keys_flush_events();
            player_keys_resync(&keys, held_now, now);
        }
        prev_blind = blind;
        if (show_player || blind) {
            key_event_t ev;
            while (keys_peek_event(&ev)) {
                act = player_keys_tick(&keys, ev.t_ms);
                if (act != PLAYER_ACT_NONE) {
                    act_t_ms = ev.t_ms;
                    break;
                }
                key_id_t ev_key = blind ? pocket_lock_key(ev.key) : ev.key;
                if (ev.pressed && keys.held != KEY_NONE && ev_key != keys.held) {
                    act = player_keys_edge(&keys, KEY_NONE, ev.t_ms);
                    if (act != PLAYER_ACT_NONE) {
                        act_t_ms = ev.t_ms;
                        break;
                    }
                }
                if (!keys_pop_event(&ev)) break;
                if (ev.pressed) {
                    if (ev_key == KEY_ENTER && seek_stop_pending &&
                        (uint32_t)(ev.t_ms - seek_stop_at) <= 120u) {
                        ok_from_scrub     = 1u;
                        seek_stop_pending = 0u;
                    } else if (ev_key != KEY_ENTER) {
                        seek_stop_pending = 0u;
                        ok_from_scrub     = 0u;
                    }
                }
                act = player_keys_edge(&keys, ev.pressed ? ev_key : KEY_NONE, ev.t_ms);
                if (act != PLAYER_ACT_NONE) {
                    act_t_ms = ev.t_ms;
                    break;
                }
            }
            if (act == PLAYER_ACT_NONE) {
                key_id_t stable = KEY_NONE;
                if (keys_take_resync(&stable)) {
                    player_keys_resync(&keys, blind ? pocket_lock_key(stable) : stable, now);
                    if (keys.track_first && scrub.speed && scrub.target != 1) {
                        scrub_set_speed(&scrub, 1);
                        ui_dirty = 1;
                    }
                    seek_stop_pending = 0u;
                    ok_from_scrub     = 0u;
                } else {
                    stable = keys_state(NULL);
                    if (blind) stable = pocket_lock_key(stable);
                    if (stable != keys.held && !keys_event_pending()) {
                        if (stable == KEY_NONE) {
                            act = player_keys_edge(&keys, KEY_NONE, now);
                        } else {
                            if (stable == KEY_ENTER && seek_stop_pending &&
                                (uint32_t)(now - seek_stop_at) <= 120u) {
                                ok_from_scrub     = 1u;
                                seek_stop_pending = 0u;
                            }
                            player_keys_resync(&keys, stable, now);
                        }
                    }
                }
                if (act == PLAYER_ACT_NONE) {
                    act = player_keys_tick(&keys, now);
                }
            }
            if (blind) {
                /* no transcript view to toggle on a dark display: a long OK is play/pause too */
                if (act == PLAYER_ACT_TOGGLE_CWX) {
                    act = PLAYER_ACT_PLAY_PAUSE;
                } else if (act != PLAYER_ACT_PLAY_PAUSE && act != PLAYER_ACT_VOL_UP && act != PLAYER_ACT_VOL_DOWN) {
                    act = PLAYER_ACT_NONE;
                }
            }
        }
        int raw_hp = keys_read_hp_detect();
        if (raw_hp != hp_cand) {
            hp_cand       = raw_hp;
            hp_cand_since = now;
        }
        int cur_hp = ((uint32_t)(now - hp_cand_since) >= 30u) ? hp_cand : hp_in;
        int prot_paused = 0;
        (void)prot_paused;
#if PLAYER_BT
        if (bt_only && aout_get_mode() != AOUT_MODE_HEADPHONES) {
            cur_hp = hp_in;                      /* output Both degraded to the headset (no tap): as before */
        }
        /* what the headset is told (AVRCP playback status, design §6.6): sent by bt_hp_poll when it changed */
        PLAYER_PLAY_STATE(eof_reached ? BT_HP_PLAY_STOPPED : paused ? BT_HP_PLAY_PAUSED : BT_HP_PLAY_PLAYING);
        bt_hp_poll();
        PLAYER_HEALTH(now, (paused || eof_reached) ? 3 : 0, 0);
        if (bt_hp_active() && bt_lowbatt_poll(now)) {
            (void)bt_hp_stop();                  /* plan step 8: low battery stops headphones mode (bt_lowbatt.h) */
            lowbatt_stop = 1;
        }
        if (aout_is_bt() && (bt_hp_vol31() != bt_seen || bt_hp_abs_vol() != abs_on)) {
            /* the headset changed its volume (absolute volume CHANGED / SetAbsoluteVolume): follow it, so the next
             * VOL key steps from the headset's value instead of jumping back. Absolute volume itself is known only
             * once the AVRCP capabilities arrive, often after playback started (silicon 2026-11-25: ~1.3 s late):
             * then the PCM gain goes back to unity, or the headset's own volume would attenuate a second time.
             * A headset that rounds absolute volume answers a VOL key with a nearby level (22 goes out as 90, comes
             * back as 88 = 21): that is the echo of the key, not a change. Keep stepping from the sent level, or a
             * rounding headset pins the next press on the same step. */
            uint8_t hs = bt_hp_vol31();
            if (hs != bt_seen) {
                bt_seen = hs;
                if (player_bt_vol_echo(hs, sent_vol, sent_ms != 0u && (uint32_t)(now - sent_ms) < PLAYER_VOL_SHOW_MS)) {
                    hs = sent_vol;                   /* the echo of the last VOL key */
                } else {
                    sent_vol    = 0xFFu;             /* the user set the volume on the headset: follow and show it */
                    last_vol_ms = now ? now : 1u;    /* show it like a VOL key */
                }
                sent_ms = 0u;
                volume  = hs;
            }
            abs_on = bt_hp_abs_vol();
            PLAYER_SET_VOL(volume);
            ui_dirty = 1;
        }
        /* the loop's route state after player_reroute() */
#define PLAYER_TAKE_ROUTE_VARS()                                                                                      \
        do {                                                                                                          \
            player_route_vars_t rv_;                                                                                  \
            rv_.hp_in = hp_in; rv_.hp_cand = hp_cand; rv_.hp_cand_since = hp_cand_since;                              \
            player_route_vars(&rv_, m, now);                                                                          \
            bt_only = rv_.bt_only; bt_route = rv_.bt_route; abs_on = rv_.abs_on; volume = rv_.volume;                 \
            hp_in = rv_.hp_in; hp_cand = rv_.hp_cand; hp_cand_since = rv_.hp_cand_since;                              \
            cur_hp = hp_in;                         /* a fresh read, not a jack edge */                               \
            /* the volume echo state belongs to the old route: on the headset, its level is the one just taken, so   \
             * the follow check does not show it as a headset change; no VOL key is in flight on the new route */    \
            bt_seen = rv_.bt_route ? rv_.volume : 0xFFu; sent_vol = 0xFFu; sent_ms = 0u;                             \
            jack_block = 0;                                                                                           \
            ui_dirty = 1;                                                                                             \
        } while (0)
        if (bt_route && !aout_is_bt() && aout_route() == AOUT_ROUTE_DAC) {
            /* headphones mode stopped under a file in output Both (BT off, fault, low battery): the speaker side
             * keeps playing (point 4 of the output rework: no pause, no reopen). The frames the tap still held for
             * the DAC went with the sink (audio_out counts them as queued): restart the DAC at the heard position,
             * as the link-lost path below does, or the speaker would jump ahead by them. Output Headphones: the same
             * for the wired jack that played with the headset (route BOTH); it is never the speaker. */
            uint8_t kept_vol = player_kept_dac_vol(m, volume);
            if (!paused && !eof_reached &&
                player_reroute(&winfo, &scrub, 0, 0, kept_vol, &data_off,
                               &played_frames, &skip_frames, &buf_pos, &buf_frames) != 0) {
                player_drop_resume_key(&act, &keys);
                paused      = 1;                     /* no output could start: hold the file (route NONE) */
                prot_paused = 1;
            }
            PLAYER_TAKE_ROUTE_VARS();
            if (aout_jack_only()) {
                volume = kept_vol;                   /* the jack goes on at the level it was playing at */
                PLAYER_SET_VOL(volume);
            }
            PA_SET((!hp_in && !paused && !eof_reached) ? 1 : 0);
            str_copy_cap(m->toast_msg, (int)sizeof(m->toast_msg),
                         ui_tr_bt_lang(m->cfg.lang, lowbatt_stop ? UI_BT_STR_LOWBATT_BT_OFF :
                                                    aout_get_mode() == AOUT_MODE_HEADPHONES ? UI_BT_STR_HP_DISCONNECTED :
                                                                                              UI_BT_STR_HP_SPK_ONLY));
            m->toast_col = UI_COL_AMBER;
            toast_until  = player_toast_deadline(now, 2000u);
        } else if (bt_route && !aout_is_bt()) {
            bt_route = 0;                            /* headphones mode stopped under the file: hold it */
            volume   = hp_in ? m->cfg.hp_vol : m->cfg.spk_vol;
            abs_on   = 0;
            PLAYER_SET_VOL(volume);
            if (!paused && !eof_reached) {
                player_drop_resume_key(&act, &keys);
                if (scrub.speed) {
                    scrub_stop(&scrub, &winfo, &data_off, &played_frames, &skip_frames, &buf_pos, &buf_frames);
                }
                paused      = 1;
                prot_paused = 1;
                PA_SET(0);
                aout_set_mute(1);
                player_pause_rewind(&winfo, &data_off, &played_frames, &buf_pos, &buf_frames, &skip_frames);
                str_copy_cap(m->toast_msg, (int)sizeof(m->toast_msg),
                             ui_tr_bt_lang(m->cfg.lang,
                                           lowbatt_stop ? UI_BT_STR_LOWBATT_BT_OFF : UI_BT_STR_HP_DISCONNECTED));
                m->toast_col = UI_COL_AMBER;
                toast_until  = player_toast_deadline(now, 2000u);
                ui_dirty     = 1;
            }
        }
        {
            uint32_t pev = bt_hp_take_player_events();
            int both_kept = 0;
            if (pev != 0u && aout_route() == AOUT_ROUTE_BOTH && !paused && !eof_reached &&
                (pev & (BT_HP_PEV_REMOTE_SUSPEND | BT_HP_PEV_START_FAILED)) == 0u) {
                /* output Both, the headset link lost or stalled: the speaker was playing this audio already, so it
                 * goes on alone from the heard position (no pause, no reopen; the ring nobody drains any more would
                 * wedge it). The headset's own pause (remote SUSPEND) and a START that failed pause as before.
                 * Output Headphones with the wired jack (route BOTH): the jack goes on alone the same way (never the
                 * speaker: aout_start takes the DAC for the jack only, aout_jack_only). */
                player_drop_resume_key(&act, &keys);
                uint8_t kept_vol = player_kept_dac_vol(m, volume);
                if (player_reroute(&winfo, &scrub, 0, 0, kept_vol, &data_off,
                                   &played_frames, &skip_frames, &buf_pos, &buf_frames) == 0 &&
                    aout_route() == AOUT_ROUTE_DAC) {
                    both_kept = 1;
                    PLAYER_TAKE_ROUTE_VARS();
                    if (aout_jack_only()) {
                        volume = kept_vol;
                        PLAYER_SET_VOL(volume);
                    }
                    PA_SET(!hp_in);
                    str_copy_cap(m->toast_msg, (int)sizeof(m->toast_msg),
                                 ui_tr_bt_lang(m->cfg.lang, aout_get_mode() == AOUT_MODE_HEADPHONES
                                                                ? UI_BT_STR_HP_DISCONNECTED : UI_BT_STR_HP_SPK_ONLY));
                    m->toast_col = UI_COL_AMBER;
                    toast_until  = player_toast_deadline(now, 2000u);
                } else {
                    PLAYER_TAKE_ROUTE_VARS();   /* no output could start: paused below (route NONE) */
                    paused      = 1;
                    prot_paused = 1;
                    PA_SET(0);
                    str_copy_cap(m->toast_msg, (int)sizeof(m->toast_msg),
                                 ui_tr_bt_lang(m->cfg.lang, UI_BT_STR_HP_DISCONNECTED));
                    m->toast_col = UI_COL_AMBER;
                    toast_until  = player_toast_deadline(now, 2000u);
                }
            }
            if (!both_kept && pev != 0u && aout_is_bt() && !paused && !eof_reached) {
                /* link lost / stalled / remote suspend / START failed (design §6.7): pause, rewind to the last
                 * heard frame (the transmit path's snapshot), like a headphone unplug. The speed dial is a lasting
                 * state (not a hold), so it ends here too, at its heard position (a frozen snapshot would also stop
                 * its silent clock, which waits for an empty queue). */
                if (scrub.speed) {
                    if (scrub_stop(&scrub, &winfo, &data_off, &played_frames, &skip_frames, &buf_pos, &buf_frames) < 0) {
                        goto playback_done;
                    }
                }
                player_drop_resume_key(&act, &keys);
                paused      = 1;
                prot_paused = 1;
                PA_SET(0);
                aout_set_mute(1);
                if (player_pause_rewind(&winfo, &data_off, &played_frames, &buf_pos, &buf_frames, &skip_frames) < 0) {
                    goto playback_done;
                }
                str_copy_cap(m->toast_msg, (int)sizeof(m->toast_msg),
                             ui_tr_bt_lang(m->cfg.lang,
                                           (pev & BT_HP_PEV_REMOTE_SUSPEND) ? UI_BT_STR_HP_PAUSED :
                                           (pev & BT_HP_PEV_START_FAILED) ? UI_BT_STR_HP_NOT_READY :
                                                                            UI_BT_STR_HP_DISCONNECTED));
                m->toast_col = UI_COL_AMBER;
                toast_until  = player_toast_deadline(now, 2000u);
                ui_dirty     = 1;
            }
        }
        if (!bt_hp_stream_ready()) {
            bt_move_block = 0;
        } else if (aout_bt_missing() && !scrub.speed && !bt_move_block) {
            /* The headset is there (connected after the fallback started, or back in output Both): the file moves to
             * it at the heard position, playing or paused as it was. This direction needs no key press (the privacy
             * rule only forbids headset -> speaker by itself). */
            int rr = player_reroute(&winfo, &scrub, paused, eof_reached, player_restart_vol(m, hp_in),
                                    &data_off, &played_frames, &skip_frames, &buf_pos, &buf_frames);
            if (rr == -2) {
                goto playback_done;
            }
            if (rr == 0) {
                PLAYER_TAKE_ROUTE_VARS();
                PA_SET((!hp_in && !paused && !eof_reached) ? 1 : 0);
                if (aout_is_bt()) {
                    str_copy_cap(m->toast_msg, (int)sizeof(m->toast_msg),
                                 ui_tr_bt_lang(m->cfg.lang, UI_BT_STR_HP_CONNECTED));
                    m->toast_col = UI_COL_GREEN;
                    toast_until  = player_toast_deadline(now, 2000u);
                }
                bt_move_block = !aout_is_bt();  /* the output did not take the headset: no retry every pass */
            } else {
                PLAYER_TAKE_ROUTE_VARS();       /* no output could start: hold the file (route NONE) */
                if (!paused && !eof_reached) {
                    player_drop_resume_key(&act, &keys);
                    paused      = 1;
                    prot_paused = 1;
                }
                PA_SET(0);
            }
        }
        /* output Headphones, a file on the headset: the jack is an extra output; its edges never pause */
        int jack_extra = aout_get_mode() == AOUT_MODE_HEADPHONES && aout_is_bt();
        int unplug = hp_in && !cur_hp && !jack_extra;
#else
        int unplug = hp_in && !cur_hp;   /* BT=0: token for token as before (the image stays byte-identical) */
#endif
        if (scrub.speed && unplug) {
            /* Back to 1x; the headphone code below then pauses at this position. */
            if (scrub_stop(&scrub, &winfo, &data_off, &played_frames, &skip_frames, &buf_pos, &buf_frames) < 0) {
                goto playback_done;
            }
            ui_dirty = 1;
        }
        if (cur_hp != hp_in) {
            int was_hp = hp_in;
            hp_in  = cur_hp;
            volume = hp_in ? m->cfg.hp_vol : m->cfg.spk_vol;
#if PLAYER_BT
            if (aout_is_bt()) {
                /* BOTH: one volume for both outputs (the headset's bt_vol, or the level its echo stands for) */
                volume = (sent_vol <= 31u) ? sent_vol : bt_hp_vol31();
            }
            aout_set_jack(hp_in);
            jack_block = 0;
#endif
            PLAYER_SET_VOL(volume);
#if PLAYER_BT
            if (was_hp && !hp_in && !paused && !eof_reached && !jack_extra) {   /* the jack beside the headset: no */
#else
            if (was_hp && !hp_in && !paused && !eof_reached) {
#endif
                player_drop_resume_key(&act, &keys);
                paused      = 1;
                prot_paused = 1;
                PA_SET(0);
                aout_set_mute(1);
                if (player_pause_rewind(&winfo, &data_off, &played_frames,
                                        &buf_pos, &buf_frames, &skip_frames) < 0) {
                    goto playback_done;
                }
                str_copy_cap(m->toast_msg, (int)sizeof(m->toast_msg),
                             ui_tr_lang(m->cfg.lang, UI_STR_TOAST_HP_PAUSED));
                m->toast_col = UI_COL_AMBER;
                toast_until  = player_toast_deadline(now, 1500u);
            } else {
                PA_SET((!hp_in && !paused && !eof_reached) ? 1 : 0);
            }
            ui_dirty = 1;
        }
#if PLAYER_BT
        /* Output Headphones, the wired jack with the headset (user request 2026-12-02): on the headset route the
         * route follows the debounced jack in place (aout_jack_follow: no headset restart, no START / SUSPEND, no
         * pause, no rewind). A plug adds the jack, which joins in step with the headset; an unplug drops it and the
         * headset plays on. The speaker amp stays off throughout (aout_spk_ok). */
        if (aout_get_mode() == AOUT_MODE_HEADPHONES && aout_is_bt() && !jack_block &&
            hp_in != (aout_route() == AOUT_ROUTE_BOTH)) {
            uint8_t jv = volume < player_dac_vol(m, 1) ? volume : player_dac_vol(m, 1);   /* = player_jack_vol */
            /* a plug waits for a refilled ring (audio_dac_start busy-waits ~50 ms while the headset lives on it),
             * at most ~300 ms after the plug */
            int jr = aout_jack_follow(jv, (uint32_t)(now - hp_cand_since) >= 330u);
            if (jr > 0) {
                PLAYER_SET_VOL(volume);
                PA_SET(0);
                ui_dirty = 1;
            } else if (jr < 0) {
                jack_block = 1;                      /* not every pass: the next jack edge or route change */
            }
        }
        if (aout_jack_only() && !hp_in && !paused && !eof_reached) {
            /* the headset is gone and the jack was the only output, and no jack now (a restart's fresh read; the
             * unplug edge above pauses already): no jack, no output, never the speaker. Pause at the heard position
             * as an unplug on the DAC route does. The route stays (muted, the amp off): the jack plugged again
             * resumes on Play, a headset that comes back takes the file (aout_bt_missing), and Play with no jack goes
             * through the play-press rules below. */
            if (scrub.speed) {
                if (scrub_stop(&scrub, &winfo, &data_off, &played_frames, &skip_frames, &buf_pos, &buf_frames) < 0) {
                    goto playback_done;
                }
            }
            player_drop_resume_key(&act, &keys);
            paused      = 1;
            prot_paused = 1;
            audio_pa_set(0);
            aout_set_mute(1);
            if (player_pause_rewind(&winfo, &data_off, &played_frames, &buf_pos, &buf_frames, &skip_frames) < 0) {
                goto playback_done;
            }
            str_copy_cap(m->toast_msg, (int)sizeof(m->toast_msg), ui_tr_lang(m->cfg.lang, UI_STR_TOAST_HP_PAUSED));
            m->toast_col = UI_COL_AMBER;
            toast_until  = player_toast_deadline(now, 1500u);
            ui_dirty     = 1;
        }
        int act_from_hs = 0;                     /* act is an AVRCP key from the headset, not a key on the device */
        if (act == PLAYER_ACT_NONE && aout_is_bt()) {
            if (prot_paused) {
                (void)bt_hp_take_key();
            } else {
                /* AVRCP keys (design §6.6): past the screen-off gate (a headset button in a pocket still works) */
                int hs_key = bt_hp_take_key();
                act_from_hs = hs_key != BT_HP_KEY_NONE;
                switch (hs_key) {
                /* PLAY from a headset that never registered our playback status resumes (paused, or at the end:
                 * from the start); while playing it pauses, as OK does (a one-button headset that always sends PLAY
                 * can still pause). In the speed dial it is OK: back to 1x, playing. */
                case BT_HP_KEY_PLAY:     act = PLAYER_ACT_PLAY_PAUSE; break;
                /* PLAY from a headset that registered our playback status (it knows we play): the same, except
                 * playing at 1x it does nothing. A wear sensor sends PLAY when put on even after the user resumed on
                 * the device meanwhile; that must not pause. */
                case BT_HP_KEY_RESUME:
                    if (!paused && !eof_reached && !(scrub.speed && scrub.target != 1)) {
                        break;
                    }
                    act = PLAYER_ACT_PLAY_PAUSE;
                    break;
                case BT_HP_KEY_PAUSE:
                    /* PAUSE / STOP only ever pause (a wear sensor's take-off; never a resume, field log 2026-12-03:
                     * a PAUSE taken as a toggle started the paused file when the headphones came off) */
                    if (paused || eof_reached) {
                        break;
                    }
                    if (scrub.speed) {
                        /* during the speed dial: leave it at the heard position, then pause as at 1x (OK on the
                         * device would only return to 1x) */
                        if (scrub_stop(&scrub, &winfo, &data_off, &played_frames, &skip_frames, &buf_pos, &buf_frames) < 0) {
                            goto playback_done;
                        }
                    }
                    ok_from_scrub = 0u;              /* a pause, not the OK that snaps a seek back to 1x playing */
                    act = PLAYER_ACT_PLAY_PAUSE;
                    break;
                /* FORWARD / BACKWARD = track skip when track_first, otherwise what a tap on RIGHT / LEFT does:
                 * a jump at 1x, a step in the speed dial */
                case BT_HP_KEY_NEXT:
                    act = keys.track_first ? PLAYER_ACT_TRACK_NEXT : keys.dial ? PLAYER_ACT_SEEK_FWD : PLAYER_ACT_JUMP_FWD;
                    keys.repeat = 0u;
                    break;
                case BT_HP_KEY_PREV:
                    act = keys.track_first ? PLAYER_ACT_TRACK_PREV : keys.dial ? PLAYER_ACT_SEEK_BACK : PLAYER_ACT_JUMP_BACK;
                    keys.repeat = 0u;
                    break;
                case BT_HP_KEY_VOL_UP:   act = PLAYER_ACT_VOL_UP; break;
                case BT_HP_KEY_VOL_DOWN: act = PLAYER_ACT_VOL_DOWN; break;
                default: break;
                }
            }
        }
#endif
        /* Music taps skip tracks on both the device and the headset. Keep the
         * configured hold/release behaviour and speed-dial steps unchanged.
         * Resolve before the paused/dead-route checks below. */
        if (m->play_lib == OPENFW_LIB_MUSIC && !(scrub.speed && scrub.target != 1)) {
            if (act == PLAYER_ACT_JUMP_FWD) act = PLAYER_ACT_TRACK_NEXT;
            else if (act == PLAYER_ACT_JUMP_BACK) act = PLAYER_ACT_TRACK_PREV;
        }
#if PLAYER_BT
        if (prot_paused) {
            player_drop_resume_key(&act, &keys);
        } else {
            int track_in_file_restart = 0;
            if ((act == PLAYER_ACT_TRACK_PREV || act == PLAYER_ACT_TRACK_NEXT) && (paused || eof_reached)) {
                uint32_t heard_now = scrub.speed ? scrub_heard(&scrub, winfo.total_samples)
                                                 : (eof_reached ? played_frames : player_heard_frames(played_frames, skip_frames));
                uint32_t dummy_target = 0u;
                int      dummy_dir    = 0;
                track_in_file_restart = player_resolve_track_skip(act, &winfo, eof_reached, heard_now,
                                                                  &dummy_target, &dummy_dir);
            }
            if (((act == PLAYER_ACT_PLAY_PAUSE && (paused || eof_reached)) ||
                 track_in_file_restart ||
                 /* the speed dial unpauses too (audible speeds write to the ring) */
                 ((act == PLAYER_ACT_SEEK_FWD || act == PLAYER_ACT_SEEK_BACK) && !scrub.speed && (paused || eof_reached) &&
                  !(!keys.track_first && !has_cwx && m->cfg.skip_mode == UI_SKIP_TRACK) &&
                  !(eof_reached && act == PLAYER_ACT_SEEK_FWD)) ||
                 /* a jump back from the end plays again */
                 (act == PLAYER_ACT_JUMP_BACK && eof_reached)) &&
                ((aout_is_bt() && !bt_hp_stream_ready()) || aout_route() == AOUT_ROUTE_NONE ||
                 (aout_jack_only() && !hp_in))) {
                /* Nothing would drain the ring (the headset link is down, or the session detached under a
                 * headphones-only file, STEP10 C15). Play pressed with the display on: the user's key starts the
                 * fallback output at the heard position (wired jack if plugged, else the speaker; Both: the speaker
                 * side alone), and the file moves back to the headset when it reconnects. Only this key may do it:
                 * a link lost while playing paused the file and never reaches the speaker by itself. Other keys
                 * (dial, jumps) stay refused, and so do a headset's own AVRCP keys (many headsets send PLAY as they
                 * reconnect, AVCTP before A2DP, or the user presses the headset during a stall: none of that is a key
                 * on the device). In Headphones mode a press on the dark display (pocket lock) is refused too; in
                 * Both the speaker is an output the user chose, so the pocket OK resumes it. Headphones with the wired
                 * jack in: the jack alone, which needs no permission (it is not the speaker, aout_jack_only), so the
                 * pocket OK resumes it too; pulled later, it pauses and the speaker stays off. The jack alone with
                 * no jack plugged any more comes here as well. */
                int rerouted = 0;
                int jack_alone = aout_get_mode() == AOUT_MODE_HEADPHONES && hp_in;
                if (act == PLAYER_ACT_PLAY_PAUSE && !act_from_hs && aout_get_mode() != AOUT_MODE_SPEAKER &&
                    (!blind || aout_get_mode() == AOUT_MODE_BOTH || jack_alone)) {
                    if (!jack_alone) {
                        aout_set_fallback_ok(1);
                    }
                    int rr = player_reroute(&winfo, &scrub, 1, eof_reached, player_restart_vol(m, hp_in),
                                            &data_off, &played_frames, &skip_frames, &buf_pos, &buf_frames);
                    if (rr == -2) {
                        goto playback_done;
                    }
                    if (rr == 0) {
                        rerouted = 1;
                        bt_move_block = 0;
                        PLAYER_TAKE_ROUTE_VARS();
                        if (aout_bt_missing()) {
                            str_copy_cap(m->toast_msg, (int)sizeof(m->toast_msg),
                                         ui_tr_bt_lang(m->cfg.lang, aout_jack_only() ? UI_BT_STR_HP_NOT_CONNECTED
                                                                                     : UI_BT_STR_HP_SPK_ONLY));
                            m->toast_col = UI_COL_AMBER;
                            toast_until  = player_toast_deadline(now, 2000u);
                        }
                    } else {
                        PLAYER_TAKE_ROUTE_VARS();
                        aout_set_fallback_ok(0);
                    }
                }
                if (!rerouted) {
                    act = PLAYER_ACT_NONE;
                    str_copy_cap(m->toast_msg, (int)sizeof(m->toast_msg), ui_tr_bt_lang(m->cfg.lang, UI_BT_STR_HP_NOT_CONNECTED));
                    m->toast_col = UI_COL_AMBER;
                    toast_until  = player_toast_deadline(now, 1500u);
                    ui_dirty     = 1;
                }
            }
        }
#endif

        int file_dir = 0; /* -1: previous file, +1: next file */
        int jump_end = 0; /* a jump forward ran into the end of the file in this pass */
        if ((act == PLAYER_ACT_JUMP_BACK || act == PLAYER_ACT_JUMP_FWD) && scrub.speed && scrub.target != 1) {
            /* the dial started under a tap (a headset key): the release steps it */
            act = (act == PLAYER_ACT_JUMP_FWD) ? PLAYER_ACT_SEEK_FWD : PLAYER_ACT_SEEK_BACK;
        }
        if (act == PLAYER_ACT_BACK) {
            ret_code = 0;
            s_player_last_user_exit = 1u;
            break;
        } else if (act == PLAYER_ACT_PLAY_PAUSE &&
                   ((scrub.speed && scrub.target != 1) || ok_from_scrub)) {
            /* Any speed other than 1x (or OK immediately following track_first SEEK_STOP):
             * snap to 1x playing without pausing. */
            ok_from_scrub = 0u;
            if (scrub.speed && scrub.target != 1) {
                scrub_set_speed(&scrub, 1);
            }
            paused = 0;
            aout_set_mute(0);
            PA_SET((!hp_in && !eof_reached) ? 1 : 0);
            PLAYER_HEALTH(now, 2, act_from_hs);
            ui_dirty = 1;
        } else if (act == PLAYER_ACT_PLAY_PAUSE) {
            if (scrub.speed) {
                /* Still handing over to 1x: finish now, then pause as at 1x. */
                if (scrub_stop(&scrub, &winfo, &data_off, &played_frames, &skip_frames, &buf_pos, &buf_frames) < 0) {
                    goto playback_done;
                }
            }
            if (eof_reached) {
                aout_flush();
                if (player_seek_to_frame(&winfo, 0u, &data_off, &played_frames) < 0) {
                    goto playback_done;
                }
                buf_pos             = 0u;
                buf_frames          = 0u;
                skip_frames         = 0u;
                eof_reached         = 0;
                paused              = 0;
                last_tr_sig         = 0u;
                m->play_pos_sec     = 0u;
                m->play_pos_ms      = 0u;
                m->play_state       = 0u;
                m->play_scrub_speed = 0;
            } else {
                paused ^= 1;
                if (paused) {
#if PLAYER_BT
                    int restart_stream = aout_pause_needs_restart();
#endif
                    aout_set_mute(1);
                    PA_SET(0);
                    if (player_pause_rewind(&winfo, &data_off, &played_frames,
                                            &buf_pos, &buf_frames, &skip_frames) < 0) {
                        goto playback_done;
                    }
#if PLAYER_BT
                    if (restart_stream) bt_hp_pause_stream();
#endif
                }
            }
            aout_set_mute(paused);
            PA_SET((!hp_in && !paused && !eof_reached) ? 1 : 0);
            PLAYER_HEALTH(now, paused ? 1 : 2, act_from_hs);
            ui_dirty = 1;
        } else if (act == PLAYER_ACT_VOL_UP || act == PLAYER_ACT_VOL_DOWN) {
            /* 10 steps (0 %..100 %) on the 32 levels; a press always moves the percent shown (ui_vol_step) */
            volume = ui_vol_step(volume, (act == PLAYER_ACT_VOL_UP) ? 1 : -1);
#if PLAYER_BT
            if (aout_is_bt()) {
                bt_hp_set_vol31(volume);             /* bt_vol (AVRCP absolute volume when the headset has it) */
                sent_vol = volume;
                sent_ms  = now ? now : 1u;
                bt_seen  = bt_hp_vol31();
            } else
#endif
            if (hp_in) {
                m->cfg.hp_vol = volume;
            } else {
                m->cfg.spk_vol = volume;
            }
            PLAYER_SET_VOL(volume);
            last_vol_ms = now ? now : 1u;
            ui_dirty    = 1;
        } else if (act == PLAYER_ACT_TOGGLE_CWX) {
            seek_stop_pending = 0u;
            ok_from_scrub     = 0u;
            if (has_cwx) {
                m->player_hide_cwx ^= 1u;
                if (!m->player_hide_cwx) {
                    last_tr_sig = 0u;
                }
                last_text_ms = now - UI_CALM_TEXT_MS;   /* the other view: draw its text now, also at 16x and faster */
                ui_dirty = 1;
            }
        } else if (act == PLAYER_ACT_SEEK_STOP) {
            if (scrub.speed && scrub.target != 1) {
                scrub_set_speed(&scrub, 1);
                seek_stop_at      = act_t_ms;
                seek_stop_pending = 1u;
                ui_dirty = 1;
            }
        } else if (act == PLAYER_ACT_TRACK_PREV || act == PLAYER_ACT_TRACK_NEXT) {
            uint32_t heard_now   = scrub.speed ? scrub_heard(&scrub, winfo.total_samples)
                                               : (eof_reached ? played_frames : player_heard_frames(played_frames, skip_frames));
            uint32_t seek_target = 0u;
            int      do_seek     = player_resolve_track_skip(act, &winfo, eof_reached, heard_now,
                                                             &seek_target, &file_dir);

            if (do_seek) {
                if (scrub.speed) {
                    if (scrub_stop(&scrub, &winfo, &data_off, &played_frames, &skip_frames, &buf_pos, &buf_frames) < 0) {
                        goto playback_done;
                    }
                }
                aout_flush();
                if (player_seek_to_frame(&winfo, (uint64_t)seek_target, &data_off, &played_frames) < 0) {
                    goto playback_done;
                }
                buf_pos             = 0u;
                buf_frames          = 0u;
                skip_frames         = (seek_target > played_frames) ? (seek_target - played_frames) : 0u;
                eof_reached         = 0;
                paused              = 0;
                last_tr_sig         = 0u;
                m->play_pos_ms      = frames_to_ms(seek_target, winfo.sample_rate);
                m->play_pos_sec     = m->play_pos_ms / 1000u;
                m->play_state       = 0u;
                m->play_scrub_speed = 0;
                (void)player_m4a_sync_chapter_tag(m, seek_target);
                aout_set_mute(0);
                PA_SET(!hp_in);
                ui_dirty            = 1;
            }
        } else if (act == PLAYER_ACT_JUMP_BACK || act == PLAYER_ACT_JUMP_FWD) {
            /* A tap at 1x, playing or paused: UI_JUMP_SEC back or forward, clamped to the file. Paused stays
             * paused. Past the end is the End state (and the next track in an autoplay folder); from the end,
             * back plays the last seconds again and forward is the next file, as RIGHT at the end always was. */
            int fwd = act == PLAYER_ACT_JUMP_FWD;
            if (eof_reached && fwd) {
                file_dir = 1;
            } else {
                if (scrub.speed) {
                    /* Still handing over to 1x: finish now, then jump from the heard position. */
                    if (scrub_stop(&scrub, &winfo, &data_off, &played_frames, &skip_frames, &buf_pos, &buf_frames) < 0) {
                        goto playback_done;
                    }
                }
                uint32_t heard = eof_reached ? played_frames : player_heard_frames(played_frames, skip_frames);
                if (fwd && winfo.format_tag == PLAYER_FMT_MP3 && !g_mp3_rt.info.duration_exact) {
                    /* Do not let an underestimated MP3 duration trigger premature End / autoplay on +10s jump:
                     * verify actual frame continuation past raw_target before clamping to winfo.total_samples. */
                    uint64_t raw_target = (uint64_t)heard + (uint64_t)UI_JUMP_SEC * (uint64_t)winfo.sample_rate;
                    if (raw_target >= (uint64_t)winfo.total_samples &&
                        player_mp3_extend_est_if_needed(&winfo, m, &dur_ms, raw_target, 0) < 0) {
                        aout_flush();
                        buf_pos       = 0u;
                        buf_frames    = 0u;
                        played_frames = heard;
                        skip_frames   = 0u;
                        goto playback_done;
                    }
                }
                uint32_t target = player_jump_target(heard, winfo.total_samples, winfo.sample_rate,
                                                     fwd ? 1 : -1, UI_JUMP_SEC);
                aout_flush();
                buf_pos = buf_frames = 0u;
                if (target >= winfo.total_samples) {
                    PA_SET(0);
                    aout_set_mute(1);
                    paused        = 0;
                    eof_reached   = 1;
                    played_frames = winfo.total_samples;
                    data_off      = winfo.data_bytes;
                    skip_frames   = 0u;
                    peak_l_pct    = 0u;
                    peak_r_pct    = 0u;
                    jump_end      = 1;
                    if (winfo.format_tag == PLAYER_FMT_MP3) {
                        g_mp3_rt.in_len = 0u;
                        g_mp3_rt.eof    = 1u;
                    } else if (winfo.format_tag == PLAYER_FMT_M4A) {
                        g_m4a_rt.eof    = 1u;
                    }
                } else {
                    if (player_seek_to_frame(&winfo, (uint64_t)target, &data_off, &played_frames) < 0) {
                        played_frames = heard;
                        skip_frames   = 0u;
                        goto playback_done;
                    }
                    skip_frames = (target > played_frames) ? (target - played_frames) : 0u;
                    eof_reached = 0;
                    aout_set_mute(paused);
                    PA_SET((!hp_in && !paused) ? 1 : 0);
                }
                last_tr_sig  = 0u;
                jump_dir     = fwd ? 1 : -1;
                last_jump_ms = now ? now : 1u;
                ui_dirty     = 1;
            }
        } else if (act == PLAYER_ACT_SEEK_BACK || act == PLAYER_ACT_SEEK_FWD) {
            int fwd = act == PLAYER_ACT_SEEK_FWD;
            int cur = scrub.speed ? scrub.target : 1;
            /* In !track_first mode, RIGHT at the end skips to the next file (a tap arrives as JUMP_FWD above,
             * this is the hold). In track_first mode, SEEK_BACK/SEEK_FWD only arrive on hold >= 350 ms and
             * always scrub. */
            if (!keys.track_first && eof_reached && fwd && cur == 1) {
                if (!keys.repeat) file_dir = 1;
            } else if (!unplug && !(eof_reached && fwd && cur == 1) && !(keys.repeat && cur == 1 && (paused || eof_reached))) {
                /* (A held key that ran into 0:00 or the end stays stopped there.) */
                int want = ui_speed_step(cur, fwd ? 1 : -1);
                if (!scrub.speed) {
                    /* From 1x, playing or paused: start the dial after the audio
                     * already queued (paused or at the end nothing is queued). */
                    uint32_t queued = (paused || eof_reached) ? 0u : aout_queued_frames();
                    uint32_t pos = eof_reached ? played_frames : played_frames + skip_frames;
#if PLAYER_BT
                    /* The dial has a single grain timeline. Join the earlier
                     * listener before submitting the first grain. */
                    if (aout_wav_running()) {
                        pos = player_heard_frames(played_frames, skip_frames);
                        queued = 0u;
                        aout_flush();
                    } else
#endif
                    if (!queued) {
                        aout_flush();
                        pos = eof_reached ? played_frames : player_heard_frames(played_frames, skip_frames);
                    }
                    buf_pos = buf_frames = 0u;
                    scrub_start(&scrub, want, pos, queued, now);
                    paused = 0;
                    eof_reached = 0;
                    aout_set_mute(0);
                    PA_SET(!hp_in);
                } else {
                    scrub_set_speed(&scrub, want);
                }
                ui_dirty = 1;
            }
        }
        if (file_dir != 0) {
            if ((file_dir > 0) ? m->play_has_next : m->play_has_prev) {
                ph_mark("PH skip_ms=", act_t_ms);
                ret_code = file_dir;
                break;
            }
            str_copy_cap(m->toast_msg, (int)sizeof(m->toast_msg),
                         ui_tr_lang(m->cfg.lang, (file_dir > 0) ? UI_STR_TOAST_END_LIST : UI_STR_TOAST_START_LIST));
            m->toast_col = UI_COL_AMBER;
            toast_until  = player_toast_deadline(now, 1500u);
            ui_dirty     = 1;
        }

        /* Synchronize any exact MP3 duration refined during a seek walk */
        if (winfo.format_tag == PLAYER_FMT_MP3 &&
            (winfo.total_samples != g_mp3_rt.info.total_samples ||
             m->play_file.duration_known != g_mp3_rt.info.duration_exact)) {
            player_mp3_sync_duration(&winfo, m, &dur_ms, g_mp3_rt.info.total_samples);
        }

        /* Refill PCM decode staging buffer & fill the DAC queue before doing display work */
        ph_poll(!paused && !eof_reached && !scrub_silent(scrub.speed) &&
                (winfo.format_tag == PLAYER_FMT_MP3 || winfo.format_tag == PLAYER_FMT_M4A)
                ? (scrub.speed ? scrub.speed : 1) : 0, &winfo);
        int eof_before_refill = eof_reached;
        if (scrub.speed) {
            if (scrub.speed > 0 && winfo.format_tag == PLAYER_FMT_MP3 && !g_mp3_rt.info.duration_exact) {
                uint64_t lookahead = (uint64_t)((scrub.next > 0) ? scrub.next : 0) +
                                     (uint64_t)winfo.sample_rate * (uint64_t)(uint32_t)scrub.speed;
                if (lookahead >= (uint64_t)winfo.total_samples) {
                    if (player_mp3_extend_est_if_needed(&winfo, m, &dur_ms, lookahead, 0) < 0) {
                        goto playback_done;
                    }
                }
            }
            int aac = winfo.format_tag == PLAYER_FMT_M4A;
            scrub_queue(&scrub, vol, &wav_ent, &winfo, pcm_buf, aac ? g_m4a_ws.scrub_tx : tx_buf,
                        aac ? M4A_SCRUB_FRAMES : tx_cap_frames, millis());
            if (winfo.format_tag == PLAYER_FMT_MP3 &&
                (winfo.total_samples != g_mp3_rt.info.total_samples ||
                 m->play_file.duration_known != g_mp3_rt.info.duration_exact)) {
                player_mp3_sync_duration(&winfo, m, &dur_ms, g_mp3_rt.info.total_samples);
            }
            if (scrub.submitted > 0u) {
                any_audio_decoded   = 1;
                any_audio_submitted = 1;
            }
            if (scrub.read_error) {
                goto playback_done;
            }
            if (scrub_at_1x(&scrub)) {
                /* Normal playback continues sample-exactly after the last 1x grain. */
                if (aac && g_m4a_rt.scrub_seq_valid && !g_m4a_rt.bad_frame_run &&
                    scrub.cont == m4a_fidx_net_start(g_m4a_rt.scrub_cur_fidx)) {
                    /* The preceding AU is already in the decoder. Reuse
                     * its overlap instead of seeking back and decoding it again. */
                    g_m4a_rt.cur_fidx = g_m4a_rt.scrub_cur_fidx;
                    g_m4a_rt.scrub_seq_valid = 0u;
                    g_m4a_rt.eof = 0u;
                    played_frames = (uint32_t)scrub.cont;
                    data_off = 0u;
                } else if (player_seek_to_frame(&winfo, (uint64_t)scrub.cont, &data_off, &played_frames) < 0) {
                    goto playback_done;
                }
                skip_frames = ((uint32_t)scrub.cont > played_frames) ? ((uint32_t)scrub.cont - played_frames) : 0u;
                buf_pos = buf_frames = 0u;
                scrub.speed = 0;
                ui_dirty = 1;
            } else if (scrub_done(&scrub, winfo.total_samples)) {
                int scrub_end_verified = 1;
                if (scrub.speed > 0 && winfo.format_tag == PLAYER_FMT_MP3 && !g_mp3_rt.info.duration_exact) {
                    int erc = player_mp3_extend_est_if_needed(&winfo, m, &dur_ms,
                                                              (uint64_t)winfo.total_samples + (uint64_t)winfo.sample_rate,
                                                              0);
                    if (erc < 0) {
                        goto playback_done;
                    }
                    if (erc > 0) {
                        scrub.finished     = 0;
                        scrub_end_verified = 0;
                    }
                }
                if (scrub_end_verified) {
                    /* Forward: land cleanly at EOF without pulsing the speaker PA ON for 1 frame.
                     * Reverse: 1x paused at 0:00. */
                    int rev = (scrub.speed < 0);
                    if (scrub_stop(&scrub, &winfo, &data_off, &played_frames, &skip_frames, &buf_pos, &buf_frames) < 0) {
                        goto playback_done;
                    }
                    PA_SET(0);
                    aout_set_mute(1);
                    if (rev) {
                        paused = 1;
                    } else {
                        paused        = 0;
                        eof_reached   = 1;
                        played_frames = winfo.total_samples;
                        data_off      = winfo.data_bytes;
                        buf_pos       = 0u;
                        buf_frames    = 0u;
                        skip_frames   = 0u;
                        peak_l_pct    = 0u;
                        peak_r_pct    = 0u;
                        if (winfo.format_tag == PLAYER_FMT_MP3) {
                            g_mp3_rt.in_len = 0u;
                            g_mp3_rt.eof    = 1u;
                        } else if (winfo.format_tag == PLAYER_FMT_M4A) {
                            g_m4a_rt.eof    = 1u;
                        }
                        aout_flush();
                    }
                    ui_dirty = 1;
                }
            }
        } else if (!paused && !eof_reached) {
#if PLAYER_BT
            if (wav_ok && aout_route() == AOUT_ROUTE_BOTH) {
                wired.primary_start = played_frames - buf_pos;
                wired.primary_count = buf_frames;
                if (aout_wav_refill(played_frames, winfo.total_samples, g_mono_tx, wired_wav_read, &wired) != 0) {
                    goto playback_done;
                }
            }
#endif
            for (unsigned iter = 0; iter < AUDIO_DAC_QUEUE_SLOTS; iter++) {
                if (buf_pos >= buf_frames) {
                    uint32_t decoded_frames = 0u;
#if PLAYER_BT
                    /* Measure production only. Including retries on a full
                     * ring would misreport a radio stall as a slow card. */
                    uint32_t refill_start = millis();
#endif
                    if (winfo.format_tag == PLAYER_FMT_MP3) {
                        if (g_mp3_rt.eof) {
                            if (aout_drain_busy()) break;
                            if (played_frames > 0u &&
                                (!g_mp3_rt.approx_seek_used || played_frames > winfo.total_samples)) {
                                if (!g_mp3_rt.approx_seek_used) {
                                    g_mp3_rt.info.duration_exact = 1u;
                                }
                                player_mp3_sync_duration(&winfo, m, &dur_ms, played_frames);
                            }
                            eof_reached = 1;
                            peak_l_pct  = 0u;
                            peak_r_pct  = 0u;
                            PA_SET(0);
                            ui_dirty    = 1;
                            break;
                        }
                        int dec_n = mp3_decode_next(vol, &wav_ent, winfo.data_offset, winfo.data_bytes,
                                                    &data_off, &g_mp3_rt.in_len,
                                                    &g_mp3_rt.cur_fidx, g_mp3_rt.cur_epoch,
                                                    g_mp3_dec_pcm);
                        if (dec_n < 0) {
                            goto playback_done;
                        }
                        if (dec_n == 0) {
                            g_mp3_rt.eof = 1u;
                            if (aout_drain_busy()) break;
                            if (played_frames > 0u &&
                                (!g_mp3_rt.approx_seek_used || played_frames > winfo.total_samples)) {
                                if (!g_mp3_rt.approx_seek_used) {
                                    g_mp3_rt.info.duration_exact = 1u;
                                }
                                player_mp3_sync_duration(&winfo, m, &dur_ms, played_frames);
                            }
                            eof_reached = 1;
                            peak_l_pct  = 0u;
                            peak_r_pct  = 0u;
                            PA_SET(0);
                            ui_dirty    = 1;
                            break;
                        }
                        any_audio_decoded = 1;
                        decoded_frames    = (uint32_t)dec_n;
                        if (played_frames >= MP3_MAX_TOTAL_SAMPLES) {
                            decoded_frames = 0u;
                            g_mp3_rt.eof   = 1u;
                        } else if ((uint64_t)played_frames + (uint64_t)decoded_frames > (uint64_t)MP3_MAX_TOTAL_SAMPLES) {
                            decoded_frames = MP3_MAX_TOTAL_SAMPLES - played_frames;
                            g_mp3_rt.eof   = 1u;
                        }
                        if ((uint64_t)played_frames + (uint64_t)decoded_frames > (uint64_t)winfo.total_samples) {
                            player_mp3_sync_duration(&winfo, m, &dur_ms, played_frames + decoded_frames);
                        }
                    } else if (winfo.format_tag == PLAYER_FMT_M4A) {
                        if (g_m4a_rt.eof || played_frames >= winfo.total_samples) {
                            g_m4a_rt.eof = 1u;
                            if (aout_drain_busy()) break;
                            eof_reached = 1;
                            peak_l_pct  = 0u;
                            peak_r_pct  = 0u;
                            PA_SET(0);
                            ui_dirty    = 1;
                            break;
                        }
                        int dec_n = m4a_decode_next(&g_m4a_rt.cur_fidx, g_m4a_ws.dec_pcm);
                        if (dec_n < 0) {
                            goto playback_done;
                        }
                        if (dec_n == 0) {
                            g_m4a_rt.eof = 1u;
                            if (aout_drain_busy()) break;
                            eof_reached = 1;
                            peak_l_pct  = 0u;
                            peak_r_pct  = 0u;
                            PA_SET(0);
                            ui_dirty    = 1;
                            break;
                        }
                        any_audio_decoded = 1;
                        decoded_frames    = (uint32_t)dec_n;
                        if (decoded_frames > winfo.total_samples - played_frames) {
                            decoded_frames = winfo.total_samples - played_frames;
                            g_m4a_rt.eof   = 1u;
                        }
                    } else {
                        if (data_off >= winfo.data_bytes || played_frames >= winfo.total_samples) {
                            if (aout_drain_busy()) break;
                            eof_reached = 1;
                            peak_l_pct  = 0u;
                            peak_r_pct  = 0u;
                            PA_SET(0);
                            ui_dirty    = 1;
                            break;
                        }
                        uint32_t chunk = wav_chunk_size(&winfo, winfo.data_bytes - data_off);
                        if (!chunk) {
                            data_off = winfo.data_bytes;
                            if (!aout_drain_busy()) {
                                eof_reached = 1;
                                peak_l_pct  = 0u;
                                peak_r_pct  = 0u;
                                PA_SET(0);
                                ui_dirty    = 1;
                            }
                            break;
                        }

                        decoded_frames = wav_read_chunk(vol, &wav_ent, &winfo, data_off, chunk, wav_pcm);
                        if (!decoded_frames) {
                            /* Preserve the heard position on media errors. Only a
                             * drained track should trigger autoplay and clear it. */
                            goto playback_done;
                        }
                        data_off += chunk;
                        any_audio_decoded = 1;

                        if (decoded_frames > winfo.total_samples - played_frames) {
                            decoded_frames = winfo.total_samples - played_frames;
                        }
                    }

                    uint32_t start_pos = 0u;
                    if (skip_frames > 0u) {
                        start_pos      = (skip_frames > decoded_frames) ? decoded_frames : skip_frames;
                        played_frames += start_pos;
                        skip_frames   -= start_pos;
                    }

                    player_pcm_peaks(pcm_buf, start_pos, decoded_frames, winfo.channels, &peak_l_pct, &peak_r_pct);
#if PLAYER_BT
                    aout_report_refill(millis() - refill_start);
#endif
                    buf_pos    = start_pos;
                    buf_frames = decoded_frames;
                }

                if (buf_pos < buf_frames) {
                    PH_BEGIN();
                    int sent;
                    if (winfo.channels == 2u) {
                        uint32_t n = buf_frames - buf_pos;
                        if (winfo.format_tag == PLAYER_FMT_MP3 && !aout_is_bt() && n > PLAYER_DAC_CHUNK_FRAMES) {
                            /* Split 1152-frame MPEG-1 blocks evenly (576 + 576) across 1024-frame
                             * DAC DMA slots instead of fragmenting slots as 1024 + 128 (2.67 ms). */
                            n = (n + 1u) / 2u;
                        }
                        sent = aout_write(&pcm_buf[buf_pos * 2u], n, 2);
#if PLAYER_BT
                    } else if (aout_is_bt()) {
                        sent = aout_write(&pcm_buf[buf_pos], buf_frames - buf_pos, 1);   /* mono ring: no expansion */
#endif
                    } else {
                        uint32_t n = buf_frames - buf_pos;
                        if (n > tx_cap_frames) {
                            n = tx_cap_frames;
                        }
                        const int16_t *src = &pcm_buf[buf_pos];
                        for (uint32_t i = 0u; i < n; i++) {
                            int16_t s = src[i];
                            tx_buf[i * 2u + 0u] = s;
                            tx_buf[i * 2u + 1u] = s;
                        }
                        sent = aout_write(tx_buf, n, 2);
                    }
                    PH_END(out);
                    ph_write(sent);
                    if (sent <= 0) {
                        break;
                    }
                    if (!any_audio_submitted) ph_mark("PH first_pcm_ms=", millis());
                    any_audio_submitted = 1;
                    buf_pos       += (uint32_t)sent;
                    played_frames += (uint32_t)sent;
                }
            }
            if (winfo.format_tag == PLAYER_FMT_MP3 &&
                (winfo.total_samples != g_mp3_rt.info.total_samples ||
                 m->play_file.duration_known != g_mp3_rt.info.duration_exact)) {
                player_mp3_sync_duration(&winfo, m, &dur_ms, g_mp3_rt.info.total_samples);
            }
        }

        if (!scrub.speed && !eof_reached && winfo.format_tag == PLAYER_FMT_MP3 && g_mp3_rt.cur_epoch != 0u) {
            /* Background reads yield at window boundaries; Pause/exit still resolve exactly. */
            int crc = player_mp3_catchup_index(&winfo, m, &dur_ms, data_off, &played_frames,
                                               buf_frames - buf_pos, paused ? UINT32_MAX : 16384u,
                                               (uint32_t *)0);
            if (crc < 0) {
                goto playback_done;
            }
            if (crc > 0) {
                ui_dirty = 1;
            }
        }

        /* Folder marked with .autoplay: the end of the track (fully drained; also
         * when the speed dial ran into it, since the dial hands the end over to
         * the normal path above) moves straight on to the next track. */
        if (((!eof_before_refill && eof_reached) || jump_end) && m->play_autoplay && m->play_has_next) {
            ret_code = PLAYER_RC_AUTO_NEXT;
            break;
        }

        /* Drive smooth LVGL animations on single-core / WASM / QEMU (no-op on dual-core CPU1) */
        if (show_player && ui_dispatch_is_animating() && (uint32_t)(now - last_anim_ms) >= 8u) {
            last_anim_ms = now;
            ui_dispatch_tick();
        }

        /* Calmer text at high speed: from UI_SPEED_CALM up, the text that follows the position (the time readout,
         * the transcript lines) is redrawn only every UI_CALM_TEXT_MS. A key still redraws at once (ui_dirty):
         * the speed pill and the footer answer it, the held text waits for its turn. The turn itself is a
         * redraw of its own, so the text moves every UI_CALM_TEXT_MS and not on the next 120 ms redraw. */
        int calm     = scrub.speed && (scrub.target >= UI_SPEED_CALM || scrub.target <= -UI_SPEED_CALM);
        int text_due = !calm || (uint32_t)(now - last_text_ms) >= UI_CALM_TEXT_MS;
        if (calm && text_due) {
            ui_dirty = 1;
        }

        /* Cached highlighting can run even when audio is low. Pause,
         * silent scrubbing and EOF have no output queue to protect. */
        int tr_paused = paused && !scrub.speed;
        int tr_idle = tr_paused || eof_reached || scrub_silent(scrub.speed);
        int tr_populated = 0;
        uint32_t tr_pos_ms = 0u;
        if (show_player && has_cwx == 1 && !m->player_hide_cwx && !ui_dirty && text_due &&
            (uint32_t)(now - last_tr_poll_ms) >= 30u) {
            last_tr_poll_ms = now;
            uint32_t heard = eof_reached ? played_frames : player_heard_frames(played_frames, skip_frames);
            if (scrub.speed) heard = scrub_heard(&scrub, winfo.total_samples);
            tr_pos_ms = frames_to_ms(heard, winfo.sample_rate);
            if (tr_pos_ms > dur_ms && dur_ms > 0u) {
                tr_pos_ms = dur_ms;
            }
            uint32_t cwx_ms = tr_pos_ms;
            if (g_player_cwx.duration_ms > 0u && cwx_ms > g_player_cwx.duration_ms) {
                cwx_ms = g_player_cwx.duration_ms;
            }
            uint32_t sig = populate_transcript_lines(m, &winfo, cwx_ms, tr_paused, tr_idle, last_tr_sig);
            tr_populated = 1;
            if (sig != last_tr_sig) {
                last_tr_sig = sig;
                ui_dirty    = 1;
            }
        }

        if (ui_dirty || (uint32_t)(now - last_ui_ms) >= 120u) {
            last_ui_ms = now;
            ui_dirty   = 0;
            if ((uint32_t)(now - telemetry_ms) >= 1000u) {
                telemetry_ms = now;
                pmu_poll_charge_manage();
                rtc_get(&m->now);
                uint32_t mv = pmu_read_vbat_mv();
                m->batt_mv    = (uint16_t)mv;
                m->batt_pct   = vbat_mv_to_pct(mv);
                m->charging   = (pmu_get_charge_state() == PMU_CHG_CHARGING) ? 1 : 0;
            }
            m->hp_plugged = hp_in;

            uint32_t pos_ms;
            if (tr_populated) {
                pos_ms = tr_pos_ms;
            } else {
                uint32_t heard  = eof_reached ? played_frames : player_heard_frames(played_frames, skip_frames);
                if (scrub.speed) heard = scrub_heard(&scrub, winfo.total_samples);
                pos_ms = frames_to_ms(heard, winfo.sample_rate);
                if (pos_ms > dur_ms && dur_ms > 0u) {
                    pos_ms = dur_ms;
                }
            }
            m->play_pos_sec     = pos_ms / 1000u;
            m->play_pos_ms      = pos_ms;
            m->play_dur_ms      = dur_ms;
            if (winfo.format_tag == PLAYER_FMT_M4A) {
                uint32_t ch_heard = eof_reached ? played_frames : player_heard_frames(played_frames, skip_frames);
                if (scrub.speed) ch_heard = scrub_heard(&scrub, winfo.total_samples);
                (void)player_m4a_sync_chapter_tag(m, ch_heard);
            }
            m->play_state       = scrub.speed ? 0u : eof_reached ? 2u : (paused ? 1u : 0u);
            m->play_scrub_speed = (int8_t)(scrub.speed && scrub.target != 1 ? scrub.target : 0);
            m->play_vol_hi      = (last_vol_ms != 0u && (uint32_t)(now - last_vol_ms) < PLAYER_VOL_SHOW_MS) ? 1u : 0u;
            if (last_jump_ms != 0u && (uint32_t)(now - last_jump_ms) >= PLAYER_JUMP_SHOW_MS) {
                last_jump_ms = 0u;
            }
            m->play_jump        = last_jump_ms ? jump_dir : 0;
            /* a turn is counted, not only flagged: CPU1 may never see the turn's own frame (latest-wins hand-off),
             * so the held frames after it carry the new play_text_seq. play_pos_sec stays live (apmem). */
            m->play_text_hold   = text_due ? 0u : 1u;
            if (text_due) {
                last_text_ms = now;
                m->play_text_seq++;
            }
#if PLAYER_BT
            m->play_bt_audio    = aout_is_bt() ? 1u : 0u;
            m->play_bt_vol      = volume;
#else
            m->play_bt_audio    = 0u;
            m->play_bt_vol      = 0u;
#endif
            m->play_vu_l        = (paused || eof_reached || scrub.speed) ? 0u : peak_l_pct;
            m->play_vu_r        = (paused || eof_reached || scrub.speed) ? 0u : peak_r_pct;

            if (show_player && has_cwx == 1 && !m->player_hide_cwx && !tr_populated && text_due) {
                uint32_t cwx_ms = pos_ms;
                if (g_player_cwx.duration_ms > 0u && cwx_ms > g_player_cwx.duration_ms) {
                    cwx_ms = g_player_cwx.duration_ms;
                }
                last_tr_sig     = populate_transcript_lines(m, &winfo, cwx_ms, tr_paused, tr_idle, last_tr_sig);
                last_tr_poll_ms = now;
            }
            if (any_audio_decoded && any_audio_submitted) {
                s_player_audio_started = 1u;
            }
            s_player_pos_calibrated = (winfo.format_tag != PLAYER_FMT_MP3 || g_mp3_rt.cur_epoch == 0u) ? 1u : 0u;
            if (s_player_pos_calibrated && !scrub_silent(scrub.speed)) {
                s_live_cal.last_cal_sec = m->play_pos_sec;
            }
            if (show_player) {
                ui_render_screen(UI_SCR_PLAYER, m);
            }
            if (m->play_tick_cb) {
                m->play_tick_cb(now); /* e.g. autoplay-folder position memory */
            }
        }

        if (!keys_event_pending() &&
            (scrub.speed || paused || eof_reached || buf_pos < buf_frames ||
            (aout_is_busy() && ((winfo.format_tag == PLAYER_FMT_MP3)
                                ? (int)g_mp3_rt.eof
                                : ((winfo.format_tag == PLAYER_FMT_M4A)
                                   ? (int)g_m4a_rt.eof
                                   : (data_off >= winfo.data_bytes || played_frames >= winfo.total_samples)))))) {
            OPENFW_TASK_WAIT();
        }
    }

playback_done:
    ph_poll(0, &winfo);
    s_live_cal.active = 0u;
    if (any_audio_decoded && any_audio_submitted) {
        player_resolve_exit_or_poweroff_pos(m, &winfo, &dur_ms, data_off, &played_frames,
                                            skip_frames, buf_frames - buf_pos, &scrub, &eof_reached);
    } else {
        s_player_pos_calibrated = 1u;
    }
#if PLAYER_BT
    if ((ret_code == 1 || ret_code == -1 || ret_code == PLAYER_RC_AUTO_NEXT) &&
        openfw_browse_starts_with_ci(dir_path, "/music")) {
        PA_SET(0);
        aout_next_track();
    } else
#endif
    {
        aout_stop();
    }
    PLAYER_PLAY_STATE(BT_HP_PLAY_STOPPED);   /* no file plays: the headset's PLAY / PAUSE have nothing to act on */
    m->play_text_hold = 0u;
    m->play_jump      = 0;
    if (!any_audio_decoded || !any_audio_submitted) {
        m->play_file.filename[0] = '\0';
        m->play_state            = 0u;
        m->play_file.resume_sec  = 0u;
    } else {
        s_player_audio_started  = 1u;
        m->play_state           = eof_reached ? 2u : (paused ? 1u : 0u);
        m->play_file.resume_sec = eof_reached ? 0u : m->play_pos_sec;
    }

    return ret_code;
}

void openfw_play_file(exfat_vol_t *vol, const char *dir_path, const char *wav_name)
{
    (void)openfw_play_file_ui(vol, dir_path, wav_name, (ui_model_t *)0);
}
