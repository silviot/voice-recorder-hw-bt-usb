/*
 * Smartlink SL6801 OpenFW `+XREC v5` Protocol Implementation
 *
 * SPDX-License-Identifier: MIT
 */
#include "openfw_xrec.h"
#include "openfw_crypto.h"
#include "openfw_mp3.h"
#include "openfw_mode_scratch.h"
#include "openfw_bench_meas.h"   /* +XREC:DBG and the GETS byte count: bench images only (OPENFW_BENCH_MEAS) */

typedef uint32_t __attribute__((may_alias)) xrec_u32_t;

static void mem_zero(void *dst, uint32_t n)
{
    uint8_t *d = (uint8_t *)dst;
    while (n > 0u && (((uintptr_t)d & 3u) != 0u)) {
        *d++ = 0u;
        n--;
    }
    xrec_u32_t *dw = (xrec_u32_t *)d;
    while (n >= 4u) {
        *dw++ = 0u;
        n -= 4u;
    }
    d = (uint8_t *)dw;
    while (n > 0u) {
        *d++ = 0u;
        n--;
    }
}

static void mem_copy(void *dst, const void *src, uint32_t n)
{
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    if ((((uintptr_t)d ^ (uintptr_t)s) & 3u) == 0u) {
        while (n > 0u && (((uintptr_t)d & 3u) != 0u)) {
            *d++ = *s++;
            n--;
        }
        xrec_u32_t *dw = (xrec_u32_t *)d;
        const xrec_u32_t *sw = (const xrec_u32_t *)s;
        while (n >= 4u) {
            *dw++ = *sw++;
            n -= 4u;
        }
        d = (uint8_t *)dw;
        s = (const uint8_t *)sw;
    }
    while (n > 0u) {
        *d++ = *s++;
        n--;
    }
}

static int str_starts_with(const char *s, const char *pfx)
{
    while (*pfx != '\0') {
        if (*s++ != *pfx++) {
            return 0;
        }
    }
    return 1;
}

static int str_eq(const char *a, const char *b)
{
    while (*a != '\0' && *b != '\0') {
        if (*a++ != *b++) {
            return 0;
        }
    }
    return (*a == *b) ? 1 : 0;
}

static void copy_cstr(char *dst, uint32_t cap, const char *src)
{
    uint32_t i = 0u;
    if (cap == 0u) {
        return;
    }
    while (src && src[i] != '\0' && (i + 1u) < cap) {
        dst[i] = src[i];
        i++;
    }
    dst[i] = '\0';
}

static int parse_u32_step(const char **pp, uint32_t *out)
{
    const char *p = *pp;
    if (*p < '0' || *p > '9') {
        return -1;
    }
    uint32_t v = 0u;
    while (*p >= '0' && *p <= '9') {
        uint32_t d = (uint32_t)(*p - '0');
        if (v > (0xFFFFFFFFu - d) / 10u) {
            return -1;
        }
        v = v * 10u + d;
        p++;
    }
    *pp  = p;
    *out = v;
    return 0;
}

static int hex_nibble(char c)
{
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f') {
        return 10 + (c - 'a');
    }
    if (c >= 'A' && c <= 'F') {
        return 10 + (c - 'A');
    }
    return -1;
}

static int decode_hex(const char *s, uint8_t *out, uint32_t bytes_cnt)
{
    for (uint32_t i = 0u; i < bytes_cnt; i++) {
        char c_hi = s[i * 2u];
        if (c_hi == '\0') {
            return -1;
        }
        int hi = hex_nibble(c_hi);
        int lo = hex_nibble(s[i * 2u + 1u]);
        if (hi < 0 || lo < 0) {
            return -1;
        }
        out[i] = (uint8_t)((hi << 4) | lo);
    }
    return (s[bytes_cnt * 2u] == '\0') ? 0 : -1;
}

static void append_str(char *dst, int *pos, int max, const char *s)
{
    while (*s != '\0' && *pos < (max - 1)) {
        dst[(*pos)++] = *s++;
    }
}

static void append_u32(char *dst, int *pos, int max, uint32_t v)
{
    char tmp[12];
    int n = 0;
    if (v == 0u) {
        if (*pos < (max - 1)) {
            dst[(*pos)++] = '0';
        }
        return;
    }
    while (v > 0u && n < 11) {
        tmp[n++] = (char)('0' + (v % 10u));
        v /= 10u;
    }
    while (n > 0 && *pos < (max - 1)) {
        dst[(*pos)++] = tmp[--n];
    }
}

static void append_2d(char *dst, int *pos, int max, uint32_t v)
{
    if (*pos + 2 < max) {
        dst[(*pos)++] = (char)('0' + ((v / 10u) % 10u));
        dst[(*pos)++] = (char)('0' + (v % 10u));
    }
}

static void append_hex(char *dst, int *pos, int max, const uint8_t *in, uint32_t nbytes)
{
    static const char hex[] = "0123456789abcdef";
    for (uint32_t i = 0u; i < nbytes && (*pos + 2) < max; i++) {
        dst[(*pos)++] = hex[in[i] >> 4];
        dst[(*pos)++] = hex[in[i] & 0x0Fu];
    }
}

static inline uint16_t xrec_get_le16(const uint8_t *p)
{
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static inline uint32_t xrec_get_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void xrec_cache_invalidate(xrec_ctx_t *ctx)
{
    if (ctx) {
        ctx->file_cache.valid      = 0u;
        ctx->file_cache.wav_probed = 0u;
        ctx->file_cache.wav_pcm_ok = 0u;
        ctx->file_cache.wav_ch     = 0u;
        ctx->file_cache.name[0]    = '\0';
        ctx->file_cache.pcm_start  = 0u;
        ctx->file_cache.pcm_end    = 0u;
    }
}

static void send_text(xrec_ctx_t *ctx, const char *s, int len)
{
    if (ctx->ops.send && len > 0) {
        (void)ctx->ops.send(ctx->user, (const uint8_t *)s, (uint16_t)len);
    }
}

static void send_err(xrec_ctx_t *ctx, const char *reason)
{
    char buf[64];
    int pos = 0;
    append_str(buf, &pos, (int)sizeof(buf), "+XREC:ERR,");
    append_str(buf, &pos, (int)sizeof(buf), reason);
    append_str(buf, &pos, (int)sizeof(buf), "\r\n");
    send_text(ctx, buf, pos);
}

/* ---- sync while recording (openfw_xrec.h; docs/BT_SYNC_SPEED_AND_RECORDING.md F1, F1b, F6, F7) ---- */
static uint8_t rec_channels(const xrec_ctx_t *ctx)
{
    return ctx->ops.rec_channels ? ctx->ops.rec_channels(ctx->user) : 0u;
}

/* Recorder-first: the recorder has audio blocks to take, so no XREC card work now (retried at the next poll). */
static int rec_ring_busy(xrec_ctx_t *ctx)
{
    if (rec_channels(ctx) == 0u || !ctx->ops.rec_pending || ctx->ops.rec_pending(ctx->user) == 0u) {
        return 0;
    }
    ctx->pace.ring_waits++;
    return 1;
}

static uint32_t pace_now_us(const xrec_ctx_t *ctx)
{
    if (ctx->ops.now_us) {
        return ctx->ops.now_us(ctx->user);
    }
    return ctx->ops.now_ms ? ctx->ops.now_ms(ctx->user) * 1000u : 0u;
}

/* +XREC:ERR,LATER,<ms>: the command is valid but waits for the end of the recording (F6). */
static void send_later(xrec_ctx_t *ctx)
{
    char reason[24];
    int pos = 0;
    append_str(reason, &pos, (int)sizeof(reason), "LATER,");
    append_u32(reason, &pos, (int)sizeof(reason), XREC_LATER_MS);
    reason[pos] = '\0';
    ctx->pace.later++;
    send_err(ctx, reason);
}

/* send_later() that reports whether the line was queued (0) or the transport refused it (-1, nothing counted). */
static int send_later_try(xrec_ctx_t *ctx)
{
    char buf[48];
    int pos = 0;
    append_str(buf, &pos, (int)sizeof(buf), "+XREC:ERR,LATER,");
    append_u32(buf, &pos, (int)sizeof(buf), XREC_LATER_MS);
    append_str(buf, &pos, (int)sizeof(buf), "\r\n");
    if (!ctx->ops.send || ctx->ops.send(ctx->user, (const uint8_t *)buf, (uint16_t)pos) != 0) {
        return -1;
    }
    ctx->pace.later++;
    return 0;
}

static uint32_t eff_rec_rate_bps(const xrec_ctx_t *ctx)
{
    uint8_t ch = rec_channels(ctx);
    uint32_t rate = ctx->pace.rate_bps;
    if (ch > 1u && rate > XREC_REC_STEREO_RATE_BPS) {
        rate = XREC_REC_STEREO_RATE_BPS;
    }
    return rate;
}

static uint32_t eff_rec_budget_us(const xrec_ctx_t *ctx)
{
    uint8_t ch = rec_channels(ctx);
    uint32_t budget = ctx->pace.budget_us;
    if (ch > 1u && budget > XREC_REC_STEREO_BUDGET_US) {
        budget = XREC_REC_STEREO_BUDGET_US;
    }
    return budget;
}

/* STAT field 10: 0 = not recording; mono/stereo: time one XREC_PACE_WINDOW takes at the effective cap. */
static uint32_t pace_ms(const xrec_ctx_t *ctx)
{
    uint8_t ch = rec_channels(ctx);
    if (ch == 0u) {
        return 0u;
    }
    uint32_t rate = eff_rec_rate_bps(ctx);
    if (rate == 0u) {
        return XREC_LATER_MS;
    }
    return (uint32_t)(((uint64_t)XREC_PACE_WINDOW * 1000u + rate - 1u) / rate);
}

/* Token bucket refill (bytes at eff_rec_rate_bps). The bucket starts full at the first pass of a recording. */
static void pace_refill(xrec_ctx_t *ctx, uint32_t now_us)
{
    uint32_t rate = eff_rec_rate_bps(ctx);
    if (!ctx->pace_live || rate == 0u) {
        ctx->pace_live   = 1u;
        ctx->pace_tokens = XREC_REC_GETS_BURST;
        ctx->pace_t_us   = now_us;
        return;
    }
    uint32_t dt = now_us - ctx->pace_t_us;               /* wraps every ~71 min: fine for a delta */
    uint64_t add = ((uint64_t)dt * rate) / 1000000u;
    if (add == 0u) {
        return;                                          /* keep pace_t_us: the fraction is not lost */
    }
    uint64_t t = (uint64_t)ctx->pace_tokens + add;
    if (t >= XREC_REC_GETS_BURST) {
        ctx->pace_tokens = XREC_REC_GETS_BURST;
        ctx->pace_t_us   = now_us;
    } else {
        ctx->pace_tokens = (uint32_t)t;
        ctx->pace_t_us  += (uint32_t)((add * 1000000u) / rate);
    }
}

static int is_safe_filename(const char *s)
{
    if (!s || s[0] == '\0') {
        return 0;
    }
    if (s[0] == '.' && (s[1] == '\0' || (s[1] == '.' && s[2] == '\0'))) {
        return 0;
    }
    uint32_t n = 0u;
    while (s[n] != '\0') {
        uint8_t ch = (uint8_t)s[n];
        if (ch < 0x20u || ch == 0x7Fu ||
            ch == '/' || ch == '\\' || ch == ':' || ch == '*' ||
            ch == '?' || ch == '"'  || ch == '<' || ch == '>' || ch == '|' ||
            n >= (EXFAT_MAX_NAME - 1u)) {
            return 0;
        }
        n++;
    }
    if (s[n - 1u] == '.' || s[n - 1u] == ' ') {
        return 0;
    }
    return 1;
}

static char lower_ascii(char c)
{
    return (c >= 'A' && c <= 'Z') ? (char)(c + ('a' - 'A')) : c;
}

static int str_eq_ci(const char *a, const char *b)
{
    while (*a != '\0' && *b != '\0') {
        if (lower_ascii(*a) != lower_ascii(*b)) {
            return 0;
        }
        a++;
        b++;
    }
    return *a == *b;
}

static int is_wav_filename(const char *s)
{
    if (!s) {
        return 0;
    }
    uint32_t n = 0u;
    while (s[n] != '\0') {
        n++;
    }
    return n > 4u && str_eq_ci(&s[n - 4u], ".wav");
}

/* Scan first <=512 B of a .wav entry for valid 16-bit LE PCM format & data bounds. */
static int parse_wav_pcm_bounds(const uint8_t *hdr, uint32_t n, uint32_t file_size, uint8_t is_live,
                                uint8_t *out_ch, uint32_t *out_start, uint32_t *out_end)
{
    if (n < 44u || file_size < 44u ||
        hdr[0] != 'R' || hdr[1] != 'I' || hdr[2] != 'F' || hdr[3] != 'F' ||
        hdr[8] != 'W' || hdr[9] != 'A' || hdr[10] != 'V' || hdr[11] != 'E') {
        return 0;
    }
    uint32_t pos    = 12u;
    uint8_t  fmt_ok = 0u;
    uint16_t ch     = 0u;
    while (pos + 8u <= n) {
        uint32_t csz = xrec_get_le32(&hdr[pos + 4u]);
        if (hdr[pos] == 'f' && hdr[pos + 1u] == 'm' && hdr[pos + 2u] == 't' && hdr[pos + 3u] == ' ') {
            if (csz < 16u || pos + 8u + 16u > n) {
                return 0;
            }
            uint16_t tag = xrec_get_le16(&hdr[pos + 8u]);
            uint16_t fch = xrec_get_le16(&hdr[pos + 10u]);
            uint16_t ba  = xrec_get_le16(&hdr[pos + 20u]);
            uint16_t bps = xrec_get_le16(&hdr[pos + 22u]);
            if (tag == 1u && (fch == 1u || fch == 2u) && bps == 16u && ba == (uint16_t)(2u * fch)) {
                fmt_ok = 1u;
                ch     = fch;
            } else {
                return 0;
            }
        } else if (hdr[pos] == 'd' && hdr[pos + 1u] == 'a' && hdr[pos + 2u] == 't' && hdr[pos + 3u] == 'a') {
            if (!fmt_ok) {
                return 0;
            }
            uint32_t dstart = pos + 8u;
            if (dstart >= file_size) {
                return 0;
            }
            uint32_t dend = file_size;
            if (!is_live) {
                uint64_t de64 = (uint64_t)dstart + (uint64_t)csz;
                if (de64 < (uint64_t)dend) {
                    dend = (uint32_t)de64;
                }
            }
            uint32_t fb   = (uint32_t)(2u * ch);
            uint32_t span = dend - dstart;
            dend = dstart + (span / fb) * fb;
            if (dend <= dstart) {
                return 0;
            }
            *out_ch    = (uint8_t)ch;
            *out_start = dstart;
            *out_end   = dend;
            return 1;
        }
        uint64_t adv = 8ull + (uint64_t)csz + ((uint64_t)csz & 1ull);
        if (pos + adv > (uint64_t)n) {
            return 0;
        }
        pos += (uint32_t)adv;
    }
    return 0;
}

/* PUT REC,<name>: only a transcript sidecar (.cwx) or compressed companion (.mp3) for an existing recording can be
 * written into /record, never a raw .wav recording or a hidden file.
 * is_safe_filename, printable ASCII, <= 30 chars (exfat_replace_file limit), not a dot-file, ends in ".cwx" or ".mp3". */
static int is_rec_sidecar_name(const char *s)
{
    if (!is_safe_filename(s) || s[0] == '.') {
        return 0;
    }
    uint32_t n = 0u;
    while (s[n] != '\0') {
        uint8_t ch = (uint8_t)s[n];
        if (ch < 0x20u || ch > 0x7Eu || n >= 30u) {
            return 0;
        }
        n++;
    }
    return n > 4u && (str_eq_ci(&s[n - 4u], ".cwx") || str_eq_ci(&s[n - 4u], ".mp3"));
}

static int is_mp3_filename(const char *s)
{
    if (!s) {
        return 0;
    }
    uint32_t n = 0u;
    while (s[n] != '\0') {
        n++;
    }
    return n > 4u && str_eq_ci(&s[n - 4u], ".mp3");
}

/* Staging location of a streamed PUT target: the temp is a dot-file (hidden from LS and the file list) in the
 * destination folder, committed by an atomic exfat_replace_file (PUTEND / OTA). */
#define XREC_REC_TMP ".xrec_rec.tmp"
static void put_stage_loc(uint8_t mode, const char **dir, const char **tmp)
{
    if (mode == XREC_PUT_CAS) {
        *dir = "/cassini";
        *tmp = ".xrec_cas.tmp";
    } else if (mode == XREC_PUT_REC) {
        *dir = "/record";
        *tmp = XREC_REC_TMP;
    } else {
        *dir = "/";
        *tmp = ".xrec_ota.tmp";
    }
}

static int put_is_named(uint8_t mode)
{
    return mode == XREC_PUT_CAS || mode == XREC_PUT_REC;
}

/* <name> with its 3-letter extension (".wav" / ".cwx", any case) swapped for new_ext; 0 when name has no such
 * extension or does not fit. */
static int swap_ext3(char *out, uint32_t cap, const char *name, const char *old_ext, const char *new_ext)
{
    uint32_t n = 0u;
    while (name[n] != '\0') {
        n++;
    }
    if (n <= 4u || n + 1u > cap || !str_eq_ci(&name[n - 4u], old_ext)) {
        return 0;
    }
    mem_copy(out, name, n - 4u);
    copy_cstr(&out[n - 4u], cap - (n - 4u), new_ext);
    return 1;
}

static int stem_eq_ci_4(const char *a, const char *b)
{
    if (!a || !b) {
        return 0;
    }
    uint32_t la = 0u, lb = 0u;
    while (a[la] != '\0') la++;
    while (b[lb] != '\0') lb++;
    if (la < 5u || lb < 5u || (la - 4u) != (lb - 4u) || a[la - 4u] != '.' || b[lb - 4u] != '.') {
        return 0;
    }
    for (uint32_t i = 0u; i < la - 4u; i++) {
        char ca = a[i];
        char cb = b[i];
        if (ca >= 'A' && ca <= 'Z') ca = (char)(ca + ('a' - 'A'));
        if (cb >= 'A' && cb <= 'Z') cb = (char)(cb + ('a' - 'A'));
        if (ca != cb) {
            return 0;
        }
    }
    return 1;
}

/* Tri-state single-extension lookup in /record: 1 = found, 0 = absent, -1 = storage I/O error */
static int rec_find_ext_state(const xrec_ctx_t *ctx, const char *any_ext_name,
                              const char *src_ext, const char *want_ext,
                              exfat_entry_t *out_ent)
{
    if (!ctx || !ctx->vol) {
        return -1;
    }
    char target[EXFAT_MAX_NAME];
    if (!swap_ext3(target, (uint32_t)sizeof(target), any_ext_name, src_ext, want_ext)) {
        return -1;
    }
    exfat_entry_t vol_root = {
        .first_cluster = ctx->vol->root_dir_cluster,
        .no_fat_chain  = 0u,
        .is_dir        = 1u,
    };
    exfat_dir_pos_t rpos = {0};
    exfat_entry_t rec_dir;
    int drc = exfat_find_in_dir_resume(ctx->vol, &vol_root, "record", &rpos, 0, 0, &rec_dir);
    if (drc == 1) {
        return 0;
    }
    if (drc != 0 || !rec_dir.is_dir) {
        return -1;
    }
    exfat_dir_pos_t fpos = {0};
    exfat_entry_t tmp;
    exfat_entry_t *dst = out_ent ? out_ent : &tmp;
    int frc = exfat_find_in_dir_resume(ctx->vol, &rec_dir, target, &fpos, 0, 0, dst);
    if (frc == 0) {
        return (!dst->is_dir && !dst->name_lossy) ? 1 : 0;
    }
    return (frc == 1) ? 0 : -1;
}

/* Tri-state audio check for <stem> in /record (.wav preferred over .mp3): 1 = present, 0 = absent, -1 = I/O error */
static int rec_stem_audio_state(const xrec_ctx_t *ctx, const char *any_ext_name, const char *src_ext,
                                exfat_entry_t *out_ent, uint8_t *out_is_mp3)
{
    int wst = rec_find_ext_state(ctx, any_ext_name, src_ext, ".wav", out_ent);
    if (wst < 0) {
        return -1;
    }
    if (wst == 1) {
        if (out_is_mp3) *out_is_mp3 = 0u;
        return 1;
    }
    int mst = rec_find_ext_state(ctx, any_ext_name, src_ext, ".mp3", out_ent);
    if (mst < 0) {
        return -1;
    }
    if (mst == 1) {
        if (out_is_mp3) *out_is_mp3 = 1u;
        return 1;
    }
    return 0;
}

typedef struct {
    const xrec_ctx_t    *ctx;
    const exfat_vol_t   *vol;
    const exfat_entry_t *ent;
} xrec_mp3_rd_t;

static int xrec_mp3_read_cb(void *user, uint64_t offset, uint8_t *dst, uint32_t len, uint32_t *out_got)
{
    const xrec_mp3_rd_t *r = (const xrec_mp3_rd_t *)user;
    if (r->ctx && r->ctx->ops.wdt_kick) {
        r->ctx->ops.wdt_kick(r->ctx->user);
    }
    return exfat_read_file(r->vol, r->ent, offset, dst, len, out_got);
}

typedef struct {
    xrec_ctx_t     *ctx;
    char            buf[512];
    int             buf_cap;
    int             pos;
    exfat_dir_pos_t batch_end;   /* right after the last entry in buf: ctx->ls_pos once buf was sent */
    uint8_t         has_end;
    uint8_t         budgeted;    /* recording: the walk yields to the recorder and the pass budget */
    uint32_t        t0;
    int             busy;
} ls_ctx_t;

static int ls_flush(ls_ctx_t *lc)
{
    if (lc->pos <= 0) {
        return 0;
    }
    if (!lc->ctx->ops.send ||
        lc->ctx->ops.send(lc->ctx->user, (const uint8_t *)lc->buf, (uint16_t)lc->pos) != 0) {
        lc->busy = 1;
        return -1;
    }
    if (lc->has_end) {
        lc->ctx->ls_pos = lc->batch_end;
        lc->has_end     = 0u;
    }
    lc->pos = 0;
    return 0;
}

static int ls_append(ls_ctx_t *lc, const char *line, int len)
{
    if (lc->pos > 0 && (lc->pos + len) > lc->buf_cap) {
        if (ls_flush(lc) != 0) {
            return -1;
        }
    }
    for (int i = 0; i < len && lc->pos < (int)sizeof(lc->buf); i++) {
        lc->buf[lc->pos++] = line[i];
    }
    return 0;
}

static int clamp_active_entry(const xrec_ctx_t *ctx, exfat_entry_t *ent)
{
    if (!ctx->ops.file_busy || ctx->ops.file_busy(ctx->user, ent->name) == 0) {
        return 0;
    }
    if (!ctx->ops.rec_flushed_size) {
        return -1;
    }
    uint32_t live_sz = ctx->ops.rec_flushed_size(ctx->user);
    if (live_sz <= 44u) {
        return -1;
    }
    if (ent->size > (uint64_t)live_sz) {
        ent->size = (uint64_t)live_sz;
    }
    if (ent->valid_data_len > ent->size) {
        ent->valid_data_len = ent->size;
    }
    return 0;
}

/* Decode a DOS 32-bit exFAT timestamp (2-second resolution), rejecting zero, un-synced (< 2025) and cold-boot
 * fallback timestamps (0x5C210000 = 2026-01-01 00:00:00). */
static int dos_stamp_valid(uint32_t stamp, uint16_t *yr, uint8_t *mo, uint8_t *dy,
                           uint8_t *hh, uint8_t *mm, uint8_t *ss)
{
    if (stamp == 0u || stamp == 0x5C210000u) {
        return 0;
    }
    uint32_t y = 1980u + (stamp >> 25);
    uint32_t m = (stamp >> 21) & 15u;
    uint32_t d = (stamp >> 16) & 31u;
    uint32_t h = (stamp >> 11) & 31u;
    uint32_t n = (stamp >> 5) & 63u;
    uint32_t s = (stamp & 31u) * 2u;
    static const uint8_t month_days[12] = { 31u, 28u, 31u, 30u, 31u, 30u, 31u, 31u, 30u, 31u, 30u, 31u };
    if (y < 2025u || y > 2099u || m < 1u || m > 12u || h > 23u || n > 59u || s > 59u) {
        return 0;
    }
    uint32_t max_d = month_days[m - 1u];
    if (m == 2u && (y % 4u == 0u) && ((y % 100u != 0u) || (y % 400u == 0u))) {
        max_d = 29u;
    }
    if (d < 1u || d > max_d) {
        return 0;
    }
    *yr = (uint16_t)y;
    *mo = (uint8_t)m;
    *dy = (uint8_t)d;
    *hh = (uint8_t)h;
    *mm = (uint8_t)n;
    *ss = (uint8_t)s;
    return 1;
}

/* The listing resumes at ctx->ls_pos, the first slot after the last entry that was sent (or skipped with nothing
 * unsent before it): a pass reads only the directory part not listed yet. */
static int ls_dir_cb(const exfat_entry_t *entry, const exfat_dir_pos_t *next, void *user)
{
    ls_ctx_t *lc = (ls_ctx_t *)user;
    /* Hidden files (e.g. a .autoplay folder marker) and lossy non-BMP aliases are not listed */
    if (!entry->is_dir && entry->name[0] != '.' && entry->name_lossy == 0u) {
        char line[160];
        int pos = 0;
        uint32_t sz = (entry->size > 0xFFFFFFFFu) ? 0xFFFFFFFFu : (uint32_t)entry->size;
        if (lc->ctx->ops.file_busy && lc->ctx->ops.file_busy(lc->ctx->user, entry->name) != 0 &&
            lc->ctx->ops.rec_flushed_size) {
            uint32_t live_sz = lc->ctx->ops.rec_flushed_size(lc->ctx->user);
            if (live_sz < sz) {
                sz = live_sz;
            }
        }
        if (lc->ctx->ls_with_time) {
            uint16_t yr = 0u;
            uint8_t mo = 0u, dy = 0u, hh = 0u, mm = 0u, ss = 0u;
            int has_time = dos_stamp_valid(entry->created_timestamp, &yr, &mo, &dy, &hh, &mm, &ss) ||
                           dos_stamp_valid(entry->modified_timestamp, &yr, &mo, &dy, &hh, &mm, &ss);
            append_str(line, &pos, (int)sizeof(line), "+XREC:FT,");
            append_u32(line, &pos, (int)sizeof(line), sz);
            append_str(line, &pos, (int)sizeof(line), ",");
            if (has_time) {
                append_u32(line, &pos, (int)sizeof(line), yr);
                append_str(line, &pos, (int)sizeof(line), "-");
                append_2d(line, &pos, (int)sizeof(line), mo);
                append_str(line, &pos, (int)sizeof(line), "-");
                append_2d(line, &pos, (int)sizeof(line), dy);
                append_str(line, &pos, (int)sizeof(line), "T");
                append_2d(line, &pos, (int)sizeof(line), hh);
                append_str(line, &pos, (int)sizeof(line), ":");
                append_2d(line, &pos, (int)sizeof(line), mm);
                append_str(line, &pos, (int)sizeof(line), ":");
                append_2d(line, &pos, (int)sizeof(line), ss);
            } else {
                append_str(line, &pos, (int)sizeof(line), "-");
            }
            append_str(line, &pos, (int)sizeof(line), ",");
            append_str(line, &pos, (int)sizeof(line), entry->name);
            append_str(line, &pos, (int)sizeof(line), "\r\n");
        } else {
            append_str(line, &pos, (int)sizeof(line), "+XREC:F,");
            append_u32(line, &pos, (int)sizeof(line), sz);
            append_str(line, &pos, (int)sizeof(line), ",");
            append_str(line, &pos, (int)sizeof(line), entry->name);
            append_str(line, &pos, (int)sizeof(line), "\r\n");
        }
        if (ls_append(lc, line, pos) != 0) {
            return 1;
        }
    }
    if (lc->pos == 0) {
        lc->ctx->ls_pos = *next;                 /* nothing unsent before this point */
    } else {
        lc->batch_end = *next;
        lc->has_end   = 1u;
    }
    return 0;
}

/* ---- transfer status for the BT screen (xrec_get_xfer) ---- */
static uint32_t xfer_now(const xrec_ctx_t *ctx)
{
    return ctx->ops.now_ms ? ctx->ops.now_ms(ctx->user) : 0u;
}

static int xfer_fresh(const xrec_ctx_t *ctx, uint32_t now)
{
    return ctx->xfer_valid && (!ctx->ops.now_ms || (uint32_t)(now - ctx->xfer_t_ms) < XREC_XFER_HOLD_MS);
}

/* Display copy: at most XREC_XFER_NAME - 1 bytes. A longer name is cut on a UTF-8 character boundary and ends in
 * U+2026 "\xE2\x80\xA6" (in ui_font_sm), so a cut that still fits the label (2-byte scripts) does not pass for the
 * full name; the label's own LONG_DOT handles names that are too wide in pixels. */
static void xfer_copy_name(char *dst, const char *src)
{
    uint32_t n = 0u;
    while (src[n] != '\0' && n < (XREC_XFER_NAME - 1u)) {
        n++;
    }
    if (src[n] == '\0') {
        mem_copy(dst, src, n + 1u);
        return;
    }
    n = XREC_XFER_NAME - 4u;           /* room for the 3-byte ellipsis + NUL */
    while (n > 0u && (((uint8_t)src[n]) & 0xC0u) == 0x80u) {
        n--;                           /* src[n] continues a character: drop its lead byte too */
    }
    mem_copy(dst, src, n);
    dst[n]      = (char)0xE2;
    dst[n + 1u] = (char)0x80;
    dst[n + 2u] = (char)0xA6;
    dst[n + 3u] = '\0';
}

/* A GETS / PUT starts: the same file within the hold time resuming mid-file continues (done never goes back, so a
 * retried window does not flicker); a start at offset 0, another file, or a stale view restarts. done is clamped to
 * total (a GETS at or past EOF moves no byte). */
static void xfer_begin(xrec_ctx_t *ctx, uint8_t upload, const char *name, uint32_t id, uint32_t done, uint32_t total)
{
    uint32_t now = xfer_now(ctx);
    char shown[XREC_XFER_NAME];
    xfer_copy_name(shown, name);
    if (total != 0u && done > total) {
        done = total;
    }
    if (done == 0u || !xfer_fresh(ctx, now) || ctx->xfer_upload != upload || ctx->xfer_id != id ||
        !str_eq(ctx->xfer_name, shown)) {
        ctx->xfer_upload = upload;
        ctx->xfer_id     = id;
        mem_copy(ctx->xfer_name, shown, sizeof(shown));
        ctx->xfer_done   = done;
    } else if (done > ctx->xfer_done) {
        ctx->xfer_done = done;
    }
    ctx->xfer_total = total;
    ctx->xfer_valid = 1u;
    ctx->xfer_t_ms  = now;
}

static void xfer_progress(xrec_ctx_t *ctx, uint8_t upload, uint32_t done)
{
    if (!ctx->xfer_valid || ctx->xfer_upload != upload) {
        return;
    }
    if (done > ctx->xfer_done) {
        ctx->xfer_done = done;
    }
    ctx->xfer_t_ms = xfer_now(ctx);
}

void xrec_get_xfer(const xrec_ctx_t *ctx, uint32_t now_ms, xrec_xfer_t *out)
{
    if (!out) {
        return;
    }
    mem_zero(out, sizeof(*out));
    if (!ctx || !xfer_fresh(ctx, now_ms)) {
        return;
    }
    out->active = 1u;
    out->upload = ctx->xfer_upload;
    mem_copy(out->name, ctx->xfer_name, sizeof(out->name));
    out->done   = ctx->xfer_done;
    out->total  = ctx->xfer_total;
}

static void handle_ping(xrec_ctx_t *ctx)
{
    char buf[128];
    int pos = 0;
    append_str(buf, &pos, (int)sizeof(buf), "+XREC:PONG,openfw_v5,v5,bound=");
    append_u32(buf, &pos, (int)sizeof(buf), ctx->bound ? 1u : 0u);
    append_str(buf, &pos, (int)sizeof(buf), ",auth=");
    append_u32(buf, &pos, (int)sizeof(buf), ctx->auth ? 1u : 0u);
    append_str(buf, &pos, (int)sizeof(buf), ",pair=");
    append_u32(buf, &pos, (int)sizeof(buf), ctx->pair_active ? 1u : 0u);
    /* capability flags (clients parse key=value and ignore unknown keys):
     * rec=1 = PUT target REC,<stem>.cwx; sync=1 = +XREC:SYNC,<pending>[,<eta_s>];
     * live=1 = best-effort live GETS of active recording up to flushed disk bytes;
     * lst=1 = +XREC:LS,T emitting +XREC:FT,<size>,<ISO-or--> ,<name>;
     * cwr=1 = prepared transcript rows appended to CWX1;
     * mp3=1 = MP3 playback + verified PUT target REC,<stem>.mp3 replacement */
    append_str(buf, &pos, (int)sizeof(buf), ",rec=1,sync=1,live=1,lst=1,getz=1,mp3=1,cwr=1\r\n");
    send_text(ctx, buf, pos);
}

static void handle_pair(xrec_ctx_t *ctx, const char *args)
{
    if (!ctx->pair_active) {
        send_err(ctx, "PAIRCLOSED");
        return;
    }
    if (rec_channels(ctx) != 0u) {
        send_later(ctx);                         /* the key is saved to the card first (F6): no PIN attempt used */
        return;
    }
    /* Expect <6-digit-pin>,<64-hex-key> without reading past NUL */
    uint32_t alen = 0u;
    while (args[alen] != '\0' && alen < 7u) {
        alen++;
    }
    int pin_ok = (alen == 7u && args[6] == ',') ? 1 : 0;
    if (pin_ok) {
        uint8_t diff = 0u;
        for (int i = 0; i < 6; i++) {
            if (args[i] < '0' || args[i] > '9') {
                pin_ok = 0;
            }
            diff |= (uint8_t)(args[i] ^ ctx->pair_pin[i]);
        }
        if (diff != 0u) {
            pin_ok = 0;
        }
    }
    if (!pin_ok) {
        ctx->pair_fails++;
        if (ctx->pair_fails >= 5u) {
            xrec_close_pairing(ctx);
        }
        send_err(ctx, "PIN");
        return;
    }
    uint8_t new_key[32];
    if (decode_hex(args + 7, new_key, 32u) != 0) {
        send_err(ctx, "BADKEY");
        return;
    }
    /* Saved first: a key that only lived in RAM worked for this session, then the old key came back from the card at the
     * next start while the phone had been told OK (review STEP10 C9). Not saved: ERR, the old binding stays and the
     * window stays open for a retry. */
    if (ctx->ops.on_bound_key && ctx->ops.on_bound_key(ctx->user, new_key) != 0) {
        mem_zero(new_key, sizeof(new_key));
        send_err(ctx, "SAVE");
        return;
    }
    mem_copy(ctx->key, new_key, 32u);
    mem_zero(new_key, sizeof(new_key));
    ctx->bound      = 1u;
    ctx->auth       = 1u;
    ctx->pair_fails = 0u;
    xrec_close_pairing(ctx);
    static const char ok[] = "+XREC:OK,PAIR\r\n";
    send_text(ctx, ok, (int)(sizeof(ok) - 1u));
}

static void handle_chal(xrec_ctx_t *ctx)
{
    if (ctx->ops.get_entropy) {
        ctx->ops.get_entropy(ctx->user, ctx->nonce);
    } else {
        for (uint32_t i = 0u; i < 16u; i++) {
            ctx->nonce[i] = (uint8_t)(0xA0u + i);
        }
    }
    ctx->chal_active = 1u;
    char buf[64];
    int pos = 0;
    append_str(buf, &pos, (int)sizeof(buf), "+XREC:CHAL,");
    append_hex(buf, &pos, (int)sizeof(buf), ctx->nonce, 16u);
    append_str(buf, &pos, (int)sizeof(buf), "\r\n");
    send_text(ctx, buf, pos);
}

static void handle_auth(xrec_ctx_t *ctx, const char *hex_mac)
{
    if (!ctx->bound) {
        send_err(ctx, "UNBOUND");
        return;
    }
    if (!ctx->chal_active) {
        send_err(ctx, "NOCHAL");
        return;
    }
    ctx->chal_active = 0u;

    uint8_t got[32], expected[32];
    if (decode_hex(hex_mac, got, 32u) != 0) {
        send_err(ctx, "AUTH");
        return;
    }
    openfw_hmac_sha256(ctx->key, 32u, ctx->nonce, 16u, expected);
    if (!openfw_ct_memeq(got, expected, 32u)) {
        send_err(ctx, "AUTH");
        return;
    }
    ctx->auth = 1u;
    static const char ok[] = "+XREC:OK,AUTH\r\n";
    send_text(ctx, ok, (int)(sizeof(ok) - 1u));
}

static void handle_stat(xrec_ctx_t *ctx)
{
    xrec_stat_t st;
    mem_zero(&st, sizeof(st));
    if (ctx->ops.get_stat) {
        ctx->ops.get_stat(ctx->user, &st);
    }
    if (st.total_mb == 0u && ctx->vol) {
        (void)exfat_stat_fs(ctx->vol, &st.free_mb, &st.total_mb);
    }
    if (rec_channels(ctx) == 0u) {
        st.rec_idx   = 0u;                       /* only a running recording is named */
        st.rec_bytes = 0u;
    } else if (st.rec_bytes == 0u && ctx->ops.rec_flushed_size) {
        st.rec_bytes = ctx->ops.rec_flushed_size(ctx->user);
    }
    st.pace_ms = pace_ms(ctx);
    char buf[160];
    int pos = 0;
    append_str(buf, &pos, (int)sizeof(buf), "+XREC:STAT,");
    append_u32(buf, &pos, (int)sizeof(buf), st.bat_pct);
    append_str(buf, &pos, (int)sizeof(buf), ",");
    append_u32(buf, &pos, (int)sizeof(buf), st.voltage_mv);
    append_str(buf, &pos, (int)sizeof(buf), ",");
    append_u32(buf, &pos, (int)sizeof(buf), st.charge_status);
    append_str(buf, &pos, (int)sizeof(buf), ",");
    append_u32(buf, &pos, (int)sizeof(buf), st.vbus);
    append_str(buf, &pos, (int)sizeof(buf), ",");
    append_u32(buf, &pos, (int)sizeof(buf), st.media_status);
    append_str(buf, &pos, (int)sizeof(buf), ",");
    append_u32(buf, &pos, (int)sizeof(buf), st.rec_sec);
    append_str(buf, &pos, (int)sizeof(buf), ",");
    append_u32(buf, &pos, (int)sizeof(buf), st.free_mb);
    append_str(buf, &pos, (int)sizeof(buf), ",");
    append_u32(buf, &pos, (int)sizeof(buf), st.total_mb);
    /* fields 9, 10, 11 (F7 / live streaming): rec_idx, pace_ms, rec_bytes */
    append_str(buf, &pos, (int)sizeof(buf), ",");
    append_u32(buf, &pos, (int)sizeof(buf), st.rec_idx);
    append_str(buf, &pos, (int)sizeof(buf), ",");
    append_u32(buf, &pos, (int)sizeof(buf), st.pace_ms);
    append_str(buf, &pos, (int)sizeof(buf), ",");
    append_u32(buf, &pos, (int)sizeof(buf), st.rec_bytes);
    append_str(buf, &pos, (int)sizeof(buf), "\r\n");
    send_text(ctx, buf, pos);
}

static void handle_rtc(xrec_ctx_t *ctx, const char *args)
{
    if (*args == '\0') {
        xrec_rtc_t rt;
        mem_zero(&rt, sizeof(rt));
        if (ctx->ops.get_rtc) {
            ctx->ops.get_rtc(ctx->user, &rt);
        }
        char buf[64];
        int pos = 0;
        append_str(buf, &pos, (int)sizeof(buf), "+XREC:RTC,");
        append_u32(buf, &pos, (int)sizeof(buf), rt.year);
        append_str(buf, &pos, (int)sizeof(buf), "-");
        append_2d(buf, &pos, (int)sizeof(buf), rt.month);
        append_str(buf, &pos, (int)sizeof(buf), "-");
        append_2d(buf, &pos, (int)sizeof(buf), rt.day);
        append_str(buf, &pos, (int)sizeof(buf), " ");
        append_2d(buf, &pos, (int)sizeof(buf), rt.hour);
        append_str(buf, &pos, (int)sizeof(buf), ":");
        append_2d(buf, &pos, (int)sizeof(buf), rt.minute);
        append_str(buf, &pos, (int)sizeof(buf), ":");
        append_2d(buf, &pos, (int)sizeof(buf), rt.second);
        append_str(buf, &pos, (int)sizeof(buf), ",");
        append_u32(buf, &pos, (int)sizeof(buf), rt.weekday);
        append_str(buf, &pos, (int)sizeof(buf), "\r\n");
        send_text(ctx, buf, pos);
        return;
    }

    if (*args != ',' || !ctx->ops.set_rtc) {
        send_err(ctx, "ARGS");
        return;
    }
    const char *p = args + 1;
    uint32_t y, m, d, hh, mm, ss, wd;
    if (parse_u32_step(&p, &y) != 0 || *p++ != ',' ||
        parse_u32_step(&p, &m) != 0 || *p++ != ',' ||
        parse_u32_step(&p, &d) != 0 || *p++ != ',' ||
        parse_u32_step(&p, &hh) != 0 || *p++ != ',' ||
        parse_u32_step(&p, &mm) != 0 || *p++ != ',' ||
        parse_u32_step(&p, &ss) != 0 || *p++ != ',' ||
        parse_u32_step(&p, &wd) != 0 || *p != '\0') {
        send_err(ctx, "ARGS");
        return;
    }
    if (y < 2000u || y > 2099u || m < 1u || m > 12u || d < 1u || d > 31u ||
        hh > 23u || mm > 59u || ss > 59u || wd > 6u) {
        send_err(ctx, "RTCRNG");
        return;
    }
    static const uint8_t mdays[12] = { 31u, 28u, 31u, 30u, 31u, 30u, 31u, 31u, 30u, 31u, 30u, 31u };
    uint32_t max_d = mdays[m - 1u];
    if (m == 2u && (y % 4u == 0u) && ((y % 100u != 0u) || (y % 400u == 0u))) {
        max_d = 29u;
    }
    if (d > max_d) {
        send_err(ctx, "RTCRNG");
        return;
    }
    if (rec_channels(ctx) != 0u) {
        /* F6: the clock is not changed under a running recording (its file times and length). OK (old clients treat
         * any other reply to a clock set as a failed sync) with LATER: not applied, set it again after REC. */
        static const char later[] = "+XREC:OK,RTC,LATER\r\n";
        ctx->pace.later++;
        send_text(ctx, later, (int)(sizeof(later) - 1u));
        return;
    }
    xrec_rtc_t rt = {
        (uint16_t)y, (uint8_t)m, (uint8_t)d,
        (uint8_t)hh, (uint8_t)mm, (uint8_t)ss, (uint8_t)wd
    };
    if (ctx->ops.set_rtc(ctx->user, &rt) != 0) {
        send_err(ctx, "RTC");
        return;
    }
    static const char ok[] = "+XREC:OK,RTC\r\n";
    send_text(ctx, ok, (int)(sizeof(ok) - 1u));
}

/* While recording: a directory walk stops before its next card read once the recorder has audio waiting or the pass
 * used its budget (F1); the next pass resumes there. */
static int rec_walk_yield(xrec_ctx_t *ctx, uint32_t t0)
{
    if (rec_channels(ctx) == 0u) {
        return 0;
    }
    if (rec_ring_busy(ctx)) {
        return 1;
    }
    if ((uint32_t)(pace_now_us(ctx) - t0) >= eff_rec_budget_us(ctx)) {
        ctx->pace.budget_stops++;
        return 1;
    }
    return 0;
}

static int lookup_yield(void *user)
{
    xrec_ctx_t *ctx = (xrec_ctx_t *)user;
    return rec_walk_yield(ctx, ctx->walk_t0);
}

static int gets_lookup_cb(const exfat_entry_t *entry, const exfat_dir_pos_t *next, void *user)
{
    (void)next;
    xrec_ctx_t *ctx = (xrec_ctx_t *)user;
    if (entry->name_lossy != 0u) {
        return 0;
    }
    if (str_eq_ci(entry->name, ctx->gets_name)) {
        ctx->gets_file = *entry;
        return 1;
    }
    return 0;
}

static int ls_yield(void *user)
{
    ls_ctx_t *lc = (ls_ctx_t *)user;
    return lc->budgeted ? rec_walk_yield(lc->ctx, lc->t0) : 0;
}

static void xrec_poll_ls(xrec_ctx_t *ctx)
{
    if (!ctx || !ctx->ls_active || !ctx->ops.send) {
        return;
    }
    if (rec_ring_busy(ctx)) {
        return;                                  /* recorder first: the directory is read at a later poll */
    }
    ls_ctx_t lc;
    lc.ctx         = ctx;
    lc.buf_cap     = (int)sizeof(lc.buf);
    if (ctx->ops.get_mtu) {
        uint16_t mtu = ctx->ops.get_mtu(ctx->user);
        if (mtu >= 64u && (int)mtu < lc.buf_cap) {
            lc.buf_cap = (int)mtu;
        }
    }
    lc.pos      = 0;
    lc.has_end  = 0u;
    lc.busy     = 0;
    lc.budgeted = (uint8_t)(rec_channels(ctx) != 0u);
    lc.t0       = lc.budgeted ? pace_now_us(ctx) : 0u;

    if (ctx->ls_has_dir) {
        exfat_dir_pos_t at = ctx->ls_pos;
        int rc = exfat_list_dir_resume(ctx->vol, &ctx->ls_dir, &at, ls_dir_cb, ls_yield, &lc);
        if (lc.busy) {
            return; /* Retry on next xrec_poll() once RFCOMM credits/queue free up */
        }
        if (rc == 2) {
            /* budget / recorder: send what was read, the next pass reads on from where this one stopped */
            if (ls_flush(&lc) == 0) {
                ctx->ls_pos = at;
            }
            return;
        }
        if (rc != 0) {
            ctx->ls_active = 0u;
            send_err(ctx, "SDIO");
            return;
        }
    }

    static const char end[] = "+XREC:END\r\n";
    if (ls_append(&lc, end, (int)(sizeof(end) - 1u)) != 0 || ls_flush(&lc) != 0) {
        return; /* Retry sending +XREC:END on next poll */
    }
    ctx->ls_active = 0u;
}

static void handle_ls(xrec_ctx_t *ctx, const char *args)
{
    uint8_t with_time = 0u;
    if (args[0] == '\0') {
        with_time = 0u;
    } else if (args[0] == ',' && args[1] == 'T' && args[2] == '\0') {
        with_time = 1u;
    } else {
        send_err(ctx, "ARGS");
        return;
    }
    if (!ctx->vol) {
        send_err(ctx, "NOSD");
        return;
    }
    /* Stop any active GETS stream so binary frames never interleave with LS text */
    ctx->gets_active  = 0u;
    ctx->gets_staged  = 0u;
    ctx->gets_lookup  = 0u;
    ctx->ls_with_time = with_time;
    ctx->ls_active    = 1u;
    mem_zero(&ctx->ls_pos, sizeof(ctx->ls_pos));
    ctx->ls_has_dir   = 0u;

    exfat_entry_t rec_dir;
    if (exfat_find_path(ctx->vol, "/record", &rec_dir) == 0 && rec_dir.is_dir) {
        ctx->ls_dir     = rec_dir;
        ctx->ls_has_dir = 1u;
    }
    xrec_poll_ls(ctx);
}

/* ctx->gets_file found: the stream starts at the next pass (gets_offset / gets_rem / gets_chunk_max already set). */
static void gets_begin(xrec_ctx_t *ctx)
{
    uint32_t off = ctx->gets_offset;
    if ((uint64_t)off < ctx->gets_file.size) {   /* at/past EOF (a resume probe) no byte moves: no transfer view */
        xfer_begin(ctx, 0u, ctx->gets_file.name, ctx->gets_file.first_cluster, off,
                   (ctx->gets_file.size > 0xFFFFFFFFull) ? 0xFFFFFFFFu : (uint32_t)ctx->gets_file.size);
    }
    ctx->gets_lookup = 0u;
    ctx->gets_staged = 0u;
    ctx->gets_active = 1u;
}

static void handle_get_common(xrec_ctx_t *ctx, const char *args, int is_stream)
{
    if (!ctx->vol) {
        send_err(ctx, "NOSD");
        return;
    }
    const char *p = args;
    uint32_t off = 0u, tot = 0u, chunk = 0u;
    if (parse_u32_step(&p, &off) != 0 || *p++ != ',' ||
        parse_u32_step(&p, &tot) != 0 || *p++ != ',' ||
        tot == 0u) {
        send_err(ctx, "ARGS");
        return;
    }
    if (is_stream) {
        if (parse_u32_step(&p, &chunk) != 0 || *p++ != ',' ||
            chunk == 0u || chunk > XREC_MAX_CHUNK) {
            send_err(ctx, "ARGS");
            return;
        }
    } else {
        if (tot > XREC_MAX_CHUNK) {
            tot = XREC_MAX_CHUNK;
        }
        chunk = tot;
    }

    if (ctx->ops.get_mtu) {
        uint16_t mtu = ctx->ops.get_mtu(ctx->user);
        if (mtu > 12u) {
            uint32_t max_payload = (uint32_t)(mtu - 12u);
            if (chunk > max_payload) {
                chunk = max_payload;
            }
        } else if (mtu > 0u) {
            chunk = 1u;
        }
    }

    if (!is_safe_filename(p)) {
        send_err(ctx, "NAME");
        return;
    }
    /* Live active-file streaming: refuse with BUSY only when no flushed bytes exist (<= 44 B) or no flushed-size hook is wired */
    if (ctx->ops.file_busy && ctx->ops.file_busy(ctx->user, p) != 0 &&
        (!ctx->ops.rec_flushed_size || ctx->ops.rec_flushed_size(ctx->user) <= 44u)) {
        ctx->pace.busy++;
        send_err(ctx, "BUSY");
        return;
    }

    exfat_entry_t found;
    int live = ctx->ops.live_entry && ctx->ops.live_entry(ctx->vol, p, &found);
    if (!live && rec_channels(ctx) != 0u) {
        /* While recording the lookup in /record (one read per 4 directory sectors) runs over the next polls within
         * the pass budget, as a GETS chunk read does (F1): a large /record never delays the recorder. The request
         * replaces any running stream / LS at once (as a found file does when idle). */
        exfat_entry_t rec_dir;
        if (exfat_find_path(ctx->vol, "/record", &rec_dir) != 0 || !rec_dir.is_dir) {
            send_err(ctx, "NOENT");
            return;
        }
        ctx->ls_active      = 0u;
        ctx->gets_active    = 0u;
        ctx->gets_staged    = 0u;
        ctx->gets_dir       = rec_dir;
        ctx->gets_offset    = off;
        ctx->gets_rem       = tot;
        ctx->gets_chunk_max = (uint16_t)chunk;
        copy_cstr(ctx->gets_name, (uint32_t)sizeof(ctx->gets_name), p);
        mem_zero(&ctx->gets_find_pos, sizeof(ctx->gets_find_pos));
        ctx->gets_lookup    = 1u;
        ctx->gets_z_mode    = 0u;
        ctx->gets_pcm_ch    = 0u;
        ctx->gets_wav_probed = 1u;
        ctx->gets_is_live   = 0u;
        ctx->gets_req_id    = 0u;
        xrec_poll(ctx);
        return;
    }

    if (!live) {
        char path[96];
        int pos = 0;
        append_str(path, &pos, (int)sizeof(path), "/record/");
        append_str(path, &pos, (int)sizeof(path), p);
        path[pos] = '\0';

        if (exfat_find_path(ctx->vol, path, &found) != 0 || found.is_dir) {
            send_err(ctx, "NOENT");
            return;
        }
    }

    /* Stop any active LS stream so text lines never interleave with binary GETS frames */
    ctx->ls_active      = 0u;
    ctx->gets_z_mode    = 0u;
    ctx->gets_pcm_ch    = 0u;
    ctx->gets_wav_probed = 1u;
    ctx->gets_is_live   = live ? 1u : 0u;
    ctx->gets_req_id    = 0u;
    ctx->gets_file      = found;
    ctx->gets_offset    = off;
    ctx->gets_rem       = tot;
    ctx->gets_chunk_max = (uint16_t)chunk;
    gets_begin(ctx);
    xrec_poll(ctx);
}

static void handle_getz(xrec_ctx_t *ctx, const char *args)
{
    if (str_starts_with(args, "STOP,")) {
        const char *sp = args + 5;
        uint32_t req_id = 0u;
        if (parse_u32_step(&sp, &req_id) != 0 || *sp != '\0' || req_id > 0xFFFFu) {
            send_err(ctx, "ARGS");
            return;
        }
        if (ctx->gets_z_mode && (req_id == 0u || (uint32_t)ctx->gets_req_id == req_id)) {
            ctx->gets_lookup = 0u;
            ctx->gets_active = 0u;
            ctx->gets_staged = 0u;
        }
        char ok[40];
        int opos = 0;
        append_str(ok, &opos, (int)sizeof(ok), "+XREC:OK,GETZ,STOP,");
        append_u32(ok, &opos, (int)sizeof(ok), req_id);
        append_str(ok, &opos, (int)sizeof(ok), "\r\n");
        send_text(ctx, ok, opos);
        return;
    }

    if (!ctx->vol) {
        send_err(ctx, "NOSD");
        return;
    }
    const char *p = args;
    uint32_t req_id = 0u, off = 0u, tot = 0u, max_blk = 0u;
    if (parse_u32_step(&p, &req_id) != 0 || *p++ != ',' ||
        req_id == 0u || req_id > 0xFFFFu ||
        parse_u32_step(&p, &off) != 0 || *p++ != ',' ||
        parse_u32_step(&p, &tot) != 0 || *p++ != ',' ||
        tot == 0u ||
        parse_u32_step(&p, &max_blk) != 0 || *p++ != ',' ||
        max_blk == 0u || max_blk > XREC_Z_MAX_BLOCK) {
        send_err(ctx, "ARGS");
        return;
    }
    if (!is_safe_filename(p)) {
        send_err(ctx, "NAME");
        return;
    }
    if (ctx->ops.file_busy && ctx->ops.file_busy(ctx->user, p) != 0 &&
        (!ctx->ops.rec_flushed_size || ctx->ops.rec_flushed_size(ctx->user) <= 44u)) {
        ctx->pace.busy++;
        send_err(ctx, "BUSY");
        return;
    }

    exfat_entry_t found;
    int live       = ctx->ops.live_entry && ctx->ops.live_entry(ctx->vol, p, &found);
    int from_cache = 0;
    if (!live && ctx->file_cache.valid && str_eq_ci(ctx->file_cache.name, p)) {
        found      = ctx->file_cache.entry;
        from_cache = 1;
    }
    if (!live && !from_cache && rec_channels(ctx) != 0u) {
        exfat_entry_t rec_dir;
        if (exfat_find_path(ctx->vol, "/record", &rec_dir) != 0 || !rec_dir.is_dir) {
            send_err(ctx, "NOENT");
            return;
        }
        ctx->ls_active       = 0u;
        ctx->gets_active     = 0u;
        ctx->gets_staged     = 0u;
        ctx->gets_z_mode     = 1u;
        ctx->gets_pcm_ch     = 0u;
        ctx->gets_wav_probed = 1u;
        ctx->gets_is_live    = 0u;
        ctx->gets_req_id     = (uint16_t)req_id;
        ctx->gets_dir        = rec_dir;
        ctx->gets_offset     = off;
        ctx->gets_rem        = tot;
        ctx->gets_chunk_max  = (uint16_t)max_blk;
        copy_cstr(ctx->gets_name, (uint32_t)sizeof(ctx->gets_name), p);
        mem_zero(&ctx->gets_find_pos, sizeof(ctx->gets_find_pos));
        ctx->gets_lookup = 1u;
        xrec_poll(ctx);
        return;
    }
    if (!live && !from_cache) {
        char path[96];
        int pos = 0;
        append_str(path, &pos, (int)sizeof(path), "/record/");
        append_str(path, &pos, (int)sizeof(path), p);
        path[pos] = '\0';
        if (exfat_find_path(ctx->vol, path, &found) != 0 || found.is_dir) {
            send_err(ctx, "NOENT");
            return;
        }
        ctx->file_cache.valid      = 1u;
        copy_cstr(ctx->file_cache.name, (uint32_t)sizeof(ctx->file_cache.name), found.name);
        ctx->file_cache.entry      = found;
        ctx->file_cache.wav_probed = 0u;
        ctx->file_cache.wav_pcm_ok = 0u;
        ctx->file_cache.wav_ch     = 0u;
        ctx->file_cache.pcm_start  = 0u;
        ctx->file_cache.pcm_end    = 0u;
    }

    ctx->ls_active      = 0u;
    ctx->gets_z_mode    = 1u;
    ctx->gets_req_id    = (uint16_t)req_id;
    ctx->gets_is_live   = live ? 1u : 0u;
    ctx->gets_file      = found;
    ctx->gets_offset    = off;
    ctx->gets_rem       = tot;
    ctx->gets_chunk_max = (uint16_t)max_blk;
    if (from_cache && ctx->file_cache.wav_probed) {
        ctx->gets_pcm_ch     = ctx->file_cache.wav_pcm_ok ? ctx->file_cache.wav_ch : 0u;
        ctx->gets_pcm_start  = ctx->file_cache.pcm_start;
        ctx->gets_pcm_end    = ctx->file_cache.pcm_end;
        ctx->gets_wav_probed = 1u;
    } else {
        ctx->gets_pcm_ch     = 0u;
        ctx->gets_pcm_start  = 0u;
        ctx->gets_pcm_end    = 0u;
        ctx->gets_wav_probed = (is_wav_filename(found.name) && found.size >= 44u) ? 0u : 1u;
    }
    gets_begin(ctx);
    xrec_poll(ctx);
}

static void abort_staged_put(xrec_ctx_t *ctx);

static void handle_del(xrec_ctx_t *ctx, const char *filename)
{
    if (!ctx->vol) {
        send_err(ctx, "NOSD");
        return;
    }
    if (!is_safe_filename(filename)) {
        send_err(ctx, "NAME");
        return;
    }
    /* the file being recorded: deleting it frees clusters the writer still fills (review STEP10 A1); likewise the
     * staging temp of a PUT REC upload in progress (its writer is open) */
    if ((ctx->ops.file_busy && ctx->ops.file_busy(ctx->user, filename) != 0) ||
        (ctx->put_stream_mode == XREC_PUT_REC && str_eq_ci(filename, XREC_REC_TMP))) {
        send_err(ctx, "BUSY");
        return;
    }
    if (filename[0] == '.') {
        send_err(ctx, "NAME");
        return;
    }
    if (rec_channels(ctx) != 0u) {
        send_later(ctx);                         /* F6: no second card writer while recording */
        return;
    }
    /* Stop any active GETS stream before deleting so freed clusters are never streamed */
    ctx->gets_active = 0u;
    ctx->gets_staged = 0u;
    ctx->gets_lookup = 0u;
    char rec_path[8u + EXFAT_MAX_NAME];
    copy_cstr(rec_path, (uint32_t)sizeof(rec_path), "/record/");
    {
        uint32_t rp = 8u;
        uint32_t rj = 0u;
        while (filename[rj] != '\0' && rp + 1u < (uint32_t)sizeof(rec_path)) {
            rec_path[rp++] = filename[rj++];
        }
        rec_path[rp] = '\0';
    }
    exfat_entry_t pre_ent;
    int existed_before   = 0;
    int replace_prepared = 0;
    if (is_wav_filename(filename)) {
        int wav_st = rec_find_ext_state(ctx, filename, ".wav", ".wav", &pre_ent);
        if (wav_st < 0) {
            send_err(ctx, "SDIO");
            return;
        }
        existed_before = (wav_st == 1) ? 1 : 0;
        if (existed_before && ctx->ops.on_file_replace_prepare) {
            exfat_entry_t mp3_ent;
            int mp3_st = rec_find_ext_state(ctx, filename, ".wav", ".mp3", &mp3_ent);
            if (mp3_st < 0) {
                send_err(ctx, "SDIO");
                return;
            }
            if (mp3_st == 1) {
                if (ctx->ops.on_file_replace_prepare(ctx->user, ctx->vol, "/record",
                                                     pre_ent.name, (uint32_t)pre_ent.size,
                                                     mp3_ent.name, (uint32_t)mp3_ent.size) != 0) {
                    send_err(ctx, "SDIO");
                    return;
                }
                replace_prepared = 1;
            }
        }
    } else {
        existed_before = (exfat_find_path(ctx->vol, rec_path, &pre_ent) == 0 && !pre_ent.is_dir) ? 1 : 0;
    }
    char cwx_name[EXFAT_MAX_NAME];
    int has_cwx_swap = swap_ext3(cwx_name, (uint32_t)sizeof(cwx_name), filename, ".wav", ".cwx") ||
                       swap_ext3(cwx_name, (uint32_t)sizeof(cwx_name), filename, ".mp3", ".cwx");
    int del_rc = exfat_delete_file(ctx->vol, "/record", filename);
    if (replace_prepared && ctx->ops.on_file_replace_finalize) {
        (void)ctx->ops.on_file_replace_finalize(ctx->user, ctx->vol, "/record");
    }
    if (del_rc != 0) {
        exfat_entry_t post_ent;
        if (existed_before && exfat_find_path(ctx->vol, rec_path, &post_ent) != 0) {
            if (has_cwx_swap) {
                int rem_st = rec_stem_audio_state(ctx, cwx_name, ".cwx", 0, 0);
                if (rem_st == 0) {
                    (void)exfat_delete_file(ctx->vol, "/record", cwx_name);
                    if (ctx->put_stream_mode == XREC_PUT_REC && stem_eq_ci_4(ctx->put_stream_name, filename)) {
                        abort_staged_put(ctx);
                        ctx->put_rec_deleted = 1u;
                    }
                } else if (ctx->put_stream_mode == XREC_PUT_REC &&
                           is_mp3_filename(ctx->put_stream_name) &&
                           stem_eq_ci_4(ctx->put_stream_name, filename) &&
                           (is_mp3_filename(filename) == (int)ctx->put_src_ext_mp3)) {
                    abort_staged_put(ctx);
                    ctx->put_rec_deleted = 1u;
                }
            }
            if (ctx->ops.on_fs_change) {
                ctx->ops.on_fs_change(ctx->user);
            }
            xrec_cache_invalidate(ctx);
        }
        send_err(ctx, "DEL");
        return;
    }
    /* A deleted recording takes its transcript sidecar and any staged companion upload with it iff BOTH .wav and .mp3
     * are definitively absent (never on a storage lookup failure): its number is reused only when nothing remains. */
    if (has_cwx_swap) {
        int rem_st = rec_stem_audio_state(ctx, cwx_name, ".cwx", 0, 0);
        if (rem_st == 0) {
            (void)exfat_delete_file(ctx->vol, "/record", cwx_name);
            if (ctx->put_stream_mode == XREC_PUT_REC && stem_eq_ci_4(ctx->put_stream_name, filename)) {
                abort_staged_put(ctx);
                ctx->put_rec_deleted = 1u;
            }
        } else if (ctx->put_stream_mode == XREC_PUT_REC &&
                   is_mp3_filename(ctx->put_stream_name) &&
                   stem_eq_ci_4(ctx->put_stream_name, filename) &&
                   (is_mp3_filename(filename) == (int)ctx->put_src_ext_mp3)) {
            abort_staged_put(ctx);
            ctx->put_rec_deleted = 1u;
        }
    }
    if (ctx->ops.on_fs_change) {
        ctx->ops.on_fs_change(ctx->user);
    }
    xrec_cache_invalidate(ctx);
    static const char ok[] = "+XREC:OK,DEL\r\n";
    send_text(ctx, ok, (int)(sizeof(ok) - 1u));
}

static void handle_recstart(xrec_ctx_t *ctx, const char *opt_name)
{
    if (opt_name && !is_safe_filename(opt_name)) {
        send_err(ctx, "NAME");
        return;
    }
    if (!ctx->ops.rec_start) {
        send_err(ctx, "UNSUP");
        return;
    }
    char out_name[80];
    mem_zero(out_name, sizeof(out_name));
    if (ctx->ops.rec_start(ctx->user, opt_name, out_name, (uint32_t)sizeof(out_name)) != 0 ||
        out_name[0] == '\0') {
        send_err(ctx, "RECSTART");
        return;
    }
    char resp[112];
    int pos = 0;
    xrec_cache_invalidate(ctx);
    append_str(resp, &pos, (int)sizeof(resp), "+XREC:OK,RECSTART,");
    append_str(resp, &pos, (int)sizeof(resp), out_name);
    append_str(resp, &pos, (int)sizeof(resp), "\r\n");
    send_text(ctx, resp, pos);
}

static void handle_recstop(xrec_ctx_t *ctx)
{
    if (!ctx->ops.rec_stop) {
        send_err(ctx, "UNSUP");
        return;
    }
    if (ctx->ops.rec_stop(ctx->user) != 0) {
        send_err(ctx, "NOTREC");
        return;
    }
    if (ctx->ops.on_fs_change) {
        ctx->ops.on_fs_change(ctx->user);
    }
    xrec_cache_invalidate(ctx);
    static const char ok[] = "+XREC:OK,RECSTOP\r\n";
    send_text(ctx, ok, (int)(sizeof(ok) - 1u));
}

static void send_put_ok(xrec_ctx_t *ctx, uint32_t offset, uint16_t chunk_len)
{
    char buf[64];
    int pos = 0;
    append_str(buf, &pos, (int)sizeof(buf), "+XREC:OK,PUT,");
    append_u32(buf, &pos, (int)sizeof(buf), offset);
    append_str(buf, &pos, (int)sizeof(buf), ",");
    append_u32(buf, &pos, (int)sizeof(buf), (uint32_t)chunk_len);
    append_str(buf, &pos, (int)sizeof(buf), "\r\n");
    send_text(ctx, buf, pos);
}

/* Closes put_writer and deletes the staging temp of mode (card writes). */
static void drop_staged_file(xrec_ctx_t *ctx, uint8_t mode)
{
    (void)exfat_close_file(&ctx->put_writer);
    if (ctx->vol && (mode == XREC_PUT_CAS || mode == XREC_PUT_REC || mode == XREC_PUT_OTA)) {
        const char *dir, *tmp;
        put_stage_loc(mode, &dir, &tmp);
        (void)exfat_delete_file(ctx->vol, dir, tmp);
    }
}

/* A staged upload of a link that went during a recording (xrec_on_disconnect) is parked in the volume
 * (exfat_park_writer): it outlives this context, so a session freed during the recording leaks no open writer (an
 * open writer keeps VolumeDirty set). Dropped here once no recording runs (or when forced), else by recorder_stop()
 * or exfat_sync() (USB mass storage, power-off), whichever comes first. */
static void orphan_put_flush(xrec_ctx_t *ctx, int force)
{
    if (!ctx->vol || !ctx->vol->parked.active) {
        ctx->put_orphan = XREC_PUT_NONE;        /* (dropped elsewhere already) */
        return;
    }
    if (!force && rec_channels(ctx) != 0u) {
        return;
    }
    ctx->put_orphan = XREC_PUT_NONE;
    (void)exfat_drop_parked(ctx->vol);
}

static void abort_staged_put(xrec_ctx_t *ctx)
{
    if (!ctx || ctx->put_stream_mode == XREC_PUT_NONE) {
        return;
    }
    drop_staged_file(ctx, ctx->put_stream_mode);
    ctx->put_stream_mode    = XREC_PUT_NONE;
    ctx->put_has_last       = 0u;
    ctx->put_tainted        = 0u;
    ctx->put_hdr_len        = 0u;
    ctx->put_written        = 0u;
    ctx->put_src_ext_mp3    = 0u;
    ctx->put_src_cluster    = 0u;
    ctx->put_src_ts         = 0u;
    ctx->put_src_size       = 0ull;
    ctx->put_stream_name[0] = '\0';
    if (ctx->xfer_upload) {
        ctx->xfer_valid = 0u;
    }
}

/* Verify source recording identity at PUTEND: 1 = valid, 0 = deleted/reused (NOENT), -1 = storage I/O error */
static int rec_verify_put_source(const xrec_ctx_t *ctx, const char *final_name)
{
    int is_mp3_up = is_mp3_filename(final_name);
    const char *up_ext   = is_mp3_up ? ".mp3" : ".cwx";
    const char *orig_ext = ctx->put_src_ext_mp3 ? ".mp3" : ".wav";
    exfat_entry_t cur;
    int st = rec_find_ext_state(ctx, final_name, up_ext, orig_ext, &cur);
    if (st < 0) {
        return -1;
    }
    if (is_mp3_up) {
        /* Compressed .mp3 replacement requires the finished source recording to be completely unchanged
         * (same first_cluster and exact byte size) and not actively recording. */
        if (st == 1 &&
            cur.first_cluster == ctx->put_src_cluster &&
            cur.size == ctx->put_src_size &&
            !(ctx->ops.file_busy && ctx->ops.file_busy(ctx->user, cur.name) != 0)) {
            return 1;
        }
        return 0;
    }

    /* For .cwx transcript sidecars, permit growth of the same recording (live checkpointing during upload)
     * as well as atomic .wav -> .mp3 replacement while still rejecting deleted/recreated recordings. */
    if (st == 1 &&
        cur.size >= ctx->put_src_size &&
        (ctx->put_src_cluster == 0u || cur.first_cluster == ctx->put_src_cluster)) {
        return 1;
    }
    const char *alt_ext = ctx->put_src_ext_mp3 ? ".wav" : ".mp3";
    int ast = rec_find_ext_state(ctx, final_name, up_ext, alt_ext, &cur);
    if (ast < 0) {
        return -1;
    }
    if (ast == 1 && st == 0) {
        return 1;
    }
    return 0;
}

static int put_validate_commit(xrec_ctx_t *ctx, uint8_t mode, const char *dir, const char *tmp,
                               const char *final_name, uint32_t total)
{
    if (ctx->put_tainted) {
        return -1;
    }
    if (mode == XREC_PUT_REC && is_mp3_filename(final_name)) {
        if (total < 24u || !ctx->vol || !dir || !tmp) {
            return -1;
        }
        char tmp_path[64];
        int tp = 0;
        append_str(tmp_path, &tp, (int)sizeof(tmp_path), dir);
        append_str(tmp_path, &tp, (int)sizeof(tmp_path), "/");
        append_str(tmp_path, &tp, (int)sizeof(tmp_path), tmp);
        tmp_path[tp] = '\0';
        exfat_entry_t staged_ent;
        if (exfat_find_path(ctx->vol, tmp_path, &staged_ent) != 0 ||
            staged_ent.is_dir || staged_ent.size != (uint64_t)total) {
            return -1;
        }
        xrec_mp3_rd_t rctx = { ctx, ctx->vol, &staged_ent };
        mp3_stream_info_t mi;
#if (defined(__arm__) && !defined(OPENFW_HOST_MMIO)) || defined(OPENFW_HOST_MODE_SCRATCH)
        /* PUTEND is mutually exclusive with Recorder (checked in handle_putend), Player, and USB MSC on CPU0. */
        _Static_assert(sizeof(g_openfw_mode_scratch) >= 4096u && 4096u >= MP3_VALIDATE_WORK_MIN,
                       "g_openfw_mode_scratch >= 4096 B");
        uint8_t *vwork    = (uint8_t *)(void *)&g_openfw_mode_scratch;
        uint32_t vwork_sz = 4096u;
#else
        static uint8_t s_xrec_mp3_val_buf[4096];
        _Static_assert(sizeof(s_xrec_mp3_val_buf) >= MP3_VALIDATE_WORK_MIN, "s_xrec_mp3_val_buf");
        uint8_t *vwork    = s_xrec_mp3_val_buf;
        uint32_t vwork_sz = (uint32_t)sizeof(s_xrec_mp3_val_buf);
#endif
        if (mp3_validate_stream(xrec_mp3_read_cb, &rctx, staged_ent.size,
                                vwork, vwork_sz, &mi) != 0) {
            return -1;
        }
        if (mi.total_samples == 0u || mi.audio_bytes < 24u ||
            (mi.channels != 1u && mi.channels != 2u)) {
            return -1;
        }
        return 0;
    }
    if (mode == XREC_PUT_REC && ctx->put_hdr_len >= 4u &&
        ctx->put_hdr[0] == 'C' && ctx->put_hdr[1] == 'W' &&
        ctx->put_hdr[2] == 'X' && ctx->put_hdr[3] == '1') {
        if (total < 64u || ctx->put_hdr_len < 32u) {
            return -1;
        }
        const uint8_t *h = ctx->put_hdr;
        uint16_t version      = (uint16_t)h[4] | ((uint16_t)h[5] << 8);
        uint32_t speakers_off = (uint32_t)h[16] | ((uint32_t)h[17] << 8) |
                                ((uint32_t)h[18] << 16) | ((uint32_t)h[19] << 24);
        uint32_t seek_off     = (uint32_t)h[20] | ((uint32_t)h[21] << 8) |
                                ((uint32_t)h[22] << 16) | ((uint32_t)h[23] << 24);
        uint32_t words_off    = (uint32_t)h[28] | ((uint32_t)h[29] << 8) |
                                ((uint32_t)h[30] << 16) | ((uint32_t)h[31] << 24);
        if (version != 1u || speakers_off < 64u || speakers_off > total ||
            seek_off < speakers_off || seek_off > total ||
            words_off < seek_off || words_off > total) {
            return -1;
        }
    }
    return 0;
}

static void handle_put_complete(xrec_ctx_t *ctx)
{
    if (!ctx->put_auth_ok || !ctx->auth) {
        send_err(ctx, "LOCKED");
        return;
    }

    uint16_t crc = openfw_crc16_ccitt_false(ctx->xfer.put_buf, ctx->put_len);
    if (crc != ctx->put_crc) {
        if (ctx->put_stream_mode != XREC_PUT_NONE &&
            ctx->put_target == ctx->put_stream_mode &&
            (!put_is_named(ctx->put_target) || str_eq(ctx->put_name, ctx->put_stream_name))) {
            ctx->put_tainted = 1u;
        }
        send_err(ctx, "CRC");
        return;
    }

    if (ctx->put_target == XREC_PUT_EXP) {
        if (!ctx->ops.exp_write) {
            send_err(ctx, "UNSUP");
            return;
        }
        if (ctx->ops.exp_write(ctx->user, ctx->put_offset, ctx->xfer.put_buf, ctx->put_len) != 0) {
            send_err(ctx, "ARG");
            return;
        }
        send_put_ok(ctx, ctx->put_offset, ctx->put_len);
        return;
    }

    if (!ctx->vol) {
        send_err(ctx, "NOSD");
        return;
    }
    if (rec_channels(ctx) != 0u) {
        send_later(ctx);                         /* F6 (recording began after the header): the staged upload stays */
        return;
    }
    orphan_put_flush(ctx, 0);                   /* before put_writer is staged again (RECSTOP + PUT in one batch) */

    if (ctx->put_stream_mode == ctx->put_target && ctx->put_has_last &&
        ctx->put_last_mode == ctx->put_target &&
        ctx->put_offset == ctx->put_last_off &&
        ctx->put_len == ctx->put_last_len &&
        ctx->put_crc == ctx->put_last_crc &&
        (!put_is_named(ctx->put_target) || str_eq(ctx->put_name, ctx->put_stream_name))) {
        xfer_progress(ctx, 1u, ctx->put_written);   /* resent chunk (lost reply): the upload is alive */
        send_put_ok(ctx, ctx->put_offset, ctx->put_len);
        return;
    }

    if (ctx->put_offset == 0u) {
        if (ctx->put_stream_mode != XREC_PUT_NONE) {
            abort_staged_put(ctx);
        }
        exfat_entry_t src_ent;
        uint8_t src_is_mp3 = 0u;
        uint32_t src_ts = 0u;
        if (ctx->put_target == XREC_PUT_REC) {
            const char *src_ext = is_mp3_filename(ctx->put_name) ? ".mp3" : ".cwx";
            int sst = rec_stem_audio_state(ctx, ctx->put_name, src_ext, &src_ent, &src_is_mp3);
            if (sst <= 0) {
                send_err(ctx, (sst < 0) ? "SDIO" : "NOENT");
                return;
            }
            if (is_mp3_filename(ctx->put_name) &&
                ctx->ops.file_busy && ctx->ops.file_busy(ctx->user, src_ent.name) != 0) {
                send_err(ctx, "BUSY");
                return;
            }
            src_ts = src_ent.modified_timestamp ? src_ent.modified_timestamp : src_ent.created_timestamp;
        }

        const char *dir;
        const char *tmp_name;
        const char *fname = put_is_named(ctx->put_target) ? ctx->put_name : "update.up";
        put_stage_loc(ctx->put_target, &dir, &tmp_name);

        if (put_is_named(ctx->put_target) && exfat_mkdir(ctx->vol, dir) != 0) {
            send_err(ctx, "SDIO");
            return;
        }

        /* Stage under temporary name so interrupted uploads never clobber existing files */
        (void)exfat_delete_file(ctx->vol, dir, tmp_name);
        uint32_t saved_ts = ctx->vol->default_timestamp;
        if (ctx->put_target == XREC_PUT_REC && is_mp3_filename(fname) && src_ts != 0u) {
            ctx->vol->default_timestamp = src_ts;
        }
        int crc_create = exfat_create_file(ctx->vol, dir, tmp_name, &ctx->put_writer);
        ctx->vol->default_timestamp = saved_ts;
        if (crc_create != 0) {
            send_err(ctx, "SDIO");
            return;
        }
        ctx->put_stream_mode = ctx->put_target;
        copy_cstr(ctx->put_stream_name, (uint32_t)sizeof(ctx->put_stream_name), fname);
        ctx->put_written     = 0u;
        ctx->put_has_last    = 0u;
        ctx->put_tainted     = 0u;
        ctx->put_hdr_len     = 0u;
        ctx->put_cwx_state   = 1u;
        ctx->put_src_ext_mp3 = (ctx->put_target == XREC_PUT_REC) ? src_is_mp3 : 0u;
        ctx->put_src_cluster = (ctx->put_target == XREC_PUT_REC) ? src_ent.first_cluster : 0u;
        ctx->put_src_ts      = (ctx->put_target == XREC_PUT_REC) ? src_ts : 0u;
        ctx->put_src_size    = (ctx->put_target == XREC_PUT_REC) ? src_ent.size : 0ull;
        xfer_begin(ctx, 1u, fname, 0u, 0u, 0u);
    } else if (ctx->put_stream_mode != ctx->put_target ||
               ctx->put_offset != ctx->put_written ||
               (put_is_named(ctx->put_target) && !str_eq(ctx->put_name, ctx->put_stream_name))) {
        send_err(ctx, "OFF");
        return;
    }

    if (ctx->put_written > (0xFFFFFFFFu - (uint32_t)ctx->put_len)) {
        abort_staged_put(ctx);
        send_err(ctx, "OFF");
        return;
    }

    /* REC / CAS: publish the temp's cluster chain after every chunk, so a temp left by a power loss or reset is a
     * normal file whose clusters the next upload's delete frees (else they stay marked used until fsck). OTA images
     * are large and skip it. */
    if (exfat_write(&ctx->put_writer, ctx->xfer.put_buf, ctx->put_len) != 0 ||
        (put_is_named(ctx->put_target) && exfat_checkpoint_file(&ctx->put_writer, 0, 0u) != 0)) {
        abort_staged_put(ctx);
        send_err(ctx, "SDIO");
        return;
    }

    if (ctx->put_target == XREC_PUT_REC && ctx->put_offset < 64u) {
        uint32_t room = 64u - ctx->put_offset;
        uint32_t take = (ctx->put_len < room) ? ctx->put_len : room;
        mem_copy(&ctx->put_hdr[ctx->put_offset], ctx->xfer.put_buf, take);
        if (ctx->put_offset + take > ctx->put_hdr_len) {
            ctx->put_hdr_len = (uint8_t)(ctx->put_offset + take);
        }
        if (ctx->put_hdr_len >= 16u &&
            ctx->put_hdr[0] == 'C' && ctx->put_hdr[1] == 'W' &&
            ctx->put_hdr[2] == 'X' && ctx->put_hdr[3] == '1') {
            uint32_t wc = (uint32_t)ctx->put_hdr[12] |
                          ((uint32_t)ctx->put_hdr[13] << 8) |
                          ((uint32_t)ctx->put_hdr[14] << 16) |
                          ((uint32_t)ctx->put_hdr[15] << 24);
            ctx->put_cwx_state = (wc > 0u) ? 1u : 2u;
        }
    }

    ctx->put_tainted    = 0u;
    ctx->put_written   += ctx->put_len;
    ctx->put_last_off   = ctx->put_offset;
    ctx->put_last_len   = ctx->put_len;
    ctx->put_last_crc   = ctx->put_crc;
    ctx->put_last_mode  = ctx->put_target;
    ctx->put_has_last   = 1u;
    xfer_progress(ctx, 1u, ctx->put_written);
    send_put_ok(ctx, ctx->put_offset, ctx->put_len);
}

static void send_putend_ok(xrec_ctx_t *ctx, uint32_t total)
{
    char resp[64];
    int pos = 0;
    append_str(resp, &pos, (int)sizeof(resp), "+XREC:OK,PUTEND,");
    append_u32(resp, &pos, (int)sizeof(resp), total);
    append_str(resp, &pos, (int)sizeof(resp), "\r\n");
    send_text(ctx, resp, pos);
}

static void handle_putend(xrec_ctx_t *ctx)
{
    if (!ctx->vol) {
        send_err(ctx, "NOSD");
        return;
    }
    if (rec_channels(ctx) != 0u && put_is_named(ctx->put_stream_mode)) {
        send_later(ctx);                         /* F6: the commit (replace) waits; the staged upload stays */
        return;
    }
    if (!put_is_named(ctx->put_stream_mode)) {
        if (ctx->put_rec_deleted) {
            ctx->put_rec_deleted = 0u;
            send_err(ctx, "NOENT");
            return;
        }
        if (ctx->put_done_valid) {
            /* repeated PUTEND after a lost reply: the commit already happened, answer it again */
            send_putend_ok(ctx, ctx->put_done_total);
            return;
        }
        send_err(ctx, "NOPUT");
        return;
    }

    const char *dir, *tmp;
    uint8_t mode = ctx->put_stream_mode;
    put_stage_loc(mode, &dir, &tmp);
    uint32_t total = ctx->put_written;
    char final_name[32];
    copy_cstr(final_name, (uint32_t)sizeof(final_name), ctx->put_stream_name);
    uint32_t saved_ts = ctx->vol->default_timestamp;
    if (mode == XREC_PUT_REC && is_mp3_filename(final_name) && ctx->put_src_ts != 0u) {
        ctx->vol->default_timestamp = ctx->put_src_ts;
    }
    int rc = exfat_close_file(&ctx->put_writer);
    ctx->vol->default_timestamp = saved_ts;
    ctx->put_stream_mode    = XREC_PUT_NONE;
    ctx->put_has_last       = 0u;
    ctx->put_written        = 0u;
    ctx->put_stream_name[0] = '\0';
    if (rc == 0 && mode == XREC_PUT_REC) {
        int src_st = rec_verify_put_source(ctx, final_name);
        if (src_st <= 0) {
            /* The source recording was deleted or replaced during upload: never commit an orphan/mismatched file */
            ctx->put_tainted     = 0u;
            ctx->put_hdr_len     = 0u;
            ctx->put_src_cluster = 0u;
            ctx->put_src_ts      = 0u;
            ctx->put_src_size    = 0ull;
            (void)exfat_delete_file(ctx->vol, dir, tmp);
            if (ctx->xfer_upload) {
                ctx->xfer_valid = 0u;
            }
            send_err(ctx, (src_st < 0) ? "SDIO" : "NOENT");
            return;
        }
    }
    if (rc == 0 && put_validate_commit(ctx, mode, dir, tmp, final_name, total) != 0) {
        ctx->put_tainted     = 0u;
        ctx->put_hdr_len     = 0u;
        ctx->put_src_cluster = 0u;
        ctx->put_src_ts      = 0u;
        ctx->put_src_size    = 0ull;
        (void)exfat_delete_file(ctx->vol, dir, tmp);
        if (ctx->xfer_upload) {
            ctx->xfer_valid = 0u;
        }
        send_err(ctx, "FMT");
        return;
    }
    ctx->put_tainted     = 0u;
    ctx->put_hdr_len     = 0u;
    ctx->put_src_cluster = 0u;
    ctx->put_src_size    = 0ull;
    saved_ts = ctx->vol->default_timestamp;
    if (mode == XREC_PUT_REC && is_mp3_filename(final_name) && ctx->put_src_ts != 0u) {
        ctx->vol->default_timestamp = ctx->put_src_ts;
    }
    ctx->put_src_ts = 0u;
    int rep_rc = (rc == 0) ? exfat_replace_file(ctx->vol, dir, tmp, final_name) : -1;
    ctx->vol->default_timestamp = saved_ts;
    if (rep_rc != 0) {
        (void)exfat_delete_file(ctx->vol, dir, tmp);
        if (ctx->xfer_upload) {
            ctx->xfer_valid = 0u;
        }
        send_err(ctx, "SDIO");
        return;
    }
    ctx->put_done_valid = 1u;
    ctx->put_done_total = total;
    if (mode == XREC_PUT_REC && !is_mp3_filename(final_name) && ctx->ops.on_rec_cwx) {
        ctx->ops.on_rec_cwx(ctx->user, final_name, ctx->put_cwx_state ? ctx->put_cwx_state : 1u);
    }
    if (ctx->ops.on_fs_change) {
        ctx->ops.on_fs_change(ctx->user);
    }
    xrec_cache_invalidate(ctx);
    send_putend_ok(ctx, total);
}

static void handle_ota(xrec_ctx_t *ctx)
{
    if (!ctx->vol) {
        send_err(ctx, "NOSD");
        return;
    }
    if (rec_channels(ctx) != 0u && ctx->put_stream_mode == XREC_PUT_OTA) {
        send_later(ctx);                         /* F6: commit + reboot wait for the end of the recording */
        return;
    }
    if (ctx->put_stream_mode != XREC_PUT_OTA || ctx->put_written < 64u) {
        send_err(ctx, "NOOTA");
        return;
    }

    int rc = exfat_close_file(&ctx->put_writer);
    ctx->put_stream_mode    = XREC_PUT_NONE;
    ctx->put_has_last       = 0u;
    ctx->put_written        = 0u;
    ctx->put_stream_name[0] = '\0';
    if (rc != 0 || exfat_replace_file(ctx->vol, "/", ".xrec_ota.tmp", "update.up") != 0) {
        (void)exfat_delete_file(ctx->vol, "/", ".xrec_ota.tmp");
        if (ctx->xfer_upload) {
            ctx->xfer_valid = 0u;
        }
        send_err(ctx, "SDIO");
        return;
    }

    static const char ok[] = "+XREC:OK,OTA\r\n";
    send_text(ctx, ok, (int)(sizeof(ok) - 1u));
    if (ctx->ops.on_ota) {
        ctx->ops.on_ota(ctx->user);
    }
}

static void handle_run(xrec_ctx_t *ctx, const char *args)
{
    if (!ctx->ops.exp_run) {
        send_err(ctx, "UNSUP");
        return;
    }
    uint32_t entry_off = 0u;
    uint32_t arg       = 0u;
    if (*args == ',') {
        const char *p = args + 1;
        if (parse_u32_step(&p, &entry_off) != 0) {
            send_err(ctx, "ARGS");
            return;
        }
        if (*p == ',') {
            p++;
            if (parse_u32_step(&p, &arg) != 0 || *p != '\0') {
                send_err(ctx, "ARGS");
                return;
            }
        } else if (*p != '\0') {
            send_err(ctx, "ARGS");
            return;
        }
    } else if (*args != '\0') {
        send_err(ctx, "ARGS");
        return;
    }

    uint32_t rc = 0u, elapsed_ms = 0u, out_len = 0u, log_widx = 0u;
    if (ctx->ops.exp_run(ctx->user, entry_off, arg, &rc, &elapsed_ms, &out_len, &log_widx) != 0) {
        send_err(ctx, "RUN");
        return;
    }

    char resp[96];
    int pos = 0;
    append_str(resp, &pos, (int)sizeof(resp), "+XREC:OK,RUN,");
    append_u32(resp, &pos, (int)sizeof(resp), rc);
    append_str(resp, &pos, (int)sizeof(resp), ",");
    append_u32(resp, &pos, (int)sizeof(resp), elapsed_ms);
    append_str(resp, &pos, (int)sizeof(resp), ",");
    append_u32(resp, &pos, (int)sizeof(resp), out_len);
    append_str(resp, &pos, (int)sizeof(resp), ",");
    append_u32(resp, &pos, (int)sizeof(resp), log_widx);
    append_str(resp, &pos, (int)sizeof(resp), "\r\n");
    send_text(ctx, resp, pos);
}

static void handle_audio_cfg_cmd(xrec_ctx_t *ctx, const char *tag,
                                 const char *rest, uint32_t field_idx,
                                 uint32_t min_v, uint32_t max_v)
{
    if (!ctx->ops.audio_cfg) {
        send_err(ctx, "UNSUP");
        return;
    }

    uint8_t cfg[4] = { 0u, 20u, 1u, 0u };
    if (ctx->ops.audio_cfg(ctx->user, 0, &cfg[0], &cfg[1], &cfg[2], &cfg[3]) != 0) {
        send_err(ctx, "FAIL");
        return;
    }

    if (*rest != '\0') {
        if (*rest != '=' && *rest != ',') {
            send_err(ctx, "ARGS");
            return;
        }
        const char *p = rest + 1;
        uint32_t val  = 0u;
        if (parse_u32_step(&p, &val) != 0 || *p != '\0' || val < min_v || val > max_v) {
            send_err(ctx, "ARGS");
            return;
        }
        cfg[field_idx] = (uint8_t)val;
        if (ctx->ops.audio_cfg(ctx->user, 1, &cfg[0], &cfg[1], &cfg[2], &cfg[3]) != 0) {
            send_err(ctx, "ARGS");
            return;
        }
    }

    char resp[48];
    int pos = 0;
    append_str(resp, &pos, (int)sizeof(resp), "+XREC:OK,");
    append_str(resp, &pos, (int)sizeof(resp), tag);
    append_str(resp, &pos, (int)sizeof(resp), ",");
    append_u32(resp, &pos, (int)sizeof(resp), cfg[field_idx]);
    append_str(resp, &pos, (int)sizeof(resp), "\r\n");
    send_text(ctx, resp, pos);
}

static void handle_log_cmd(xrec_ctx_t *ctx, const char *args)
{
    if (str_eq(args, ",CLEAR")) {
        if (!ctx->ops.reset_log) {
            send_err(ctx, "UNSUP");
            return;
        }
        ctx->ops.reset_log(ctx->user);
        static const char ok[] = "+XREC:OK,LOG,CLEAR\r\n";
        send_text(ctx, ok, (int)(sizeof(ok) - 1u));
        return;
    }

    if (!ctx->ops.read_log) {
        send_err(ctx, "UNSUP");
        return;
    }

    uint32_t off = 0u;
    uint32_t req = 512u;
    if (*args == ',') {
        const char *p = args + 1;
        if (parse_u32_step(&p, &off) != 0) {
            send_err(ctx, "ARGS");
            return;
        }
        if (*p == ',') {
            p++;
            if (parse_u32_step(&p, &req) != 0 || *p != '\0') {
                send_err(ctx, "ARGS");
                return;
            }
        } else if (*p != '\0') {
            send_err(ctx, "ARGS");
            return;
        }
    } else if (*args != '\0') {
        send_err(ctx, "ARGS");
        return;
    }

    if (req == 0u) {
        send_err(ctx, "ARGS");
        return;
    }
    if (req > 512u) {
        req = 512u;
    }

    /* Read log payload directly into &frame[64] and prepend header in-place (no tmp[512]) */
    uint8_t frame[64u + 512u];
    uint32_t widx   = 0u;
    uint32_t actual = ctx->ops.read_log(ctx->user, off, &frame[64], req, &widx);
    if (actual > 512u) {
        actual = 512u;
    }

    char hdr[64];
    int hlen = 0;
    append_str(hdr, &hlen, (int)sizeof(hdr), "+XREC:LOG,");
    append_u32(hdr, &hlen, (int)sizeof(hdr), off);
    append_str(hdr, &hlen, (int)sizeof(hdr), ",");
    append_u32(hdr, &hlen, (int)sizeof(hdr), actual);
    append_str(hdr, &hlen, (int)sizeof(hdr), ",");
    append_u32(hdr, &hlen, (int)sizeof(hdr), widx);
    append_str(hdr, &hlen, (int)sizeof(hdr), ":");

    uint8_t *start = &frame[64u - (uint32_t)hlen];
    mem_copy(start, hdr, (uint32_t)hlen);
    if (ctx->ops.send) {
        (void)ctx->ops.send(ctx->user, start, (uint16_t)((uint32_t)hlen + actual));
    }
}

#if OPENFW_BENCH_MEAS
/* +XREC:DBG (bench images only; docs/XREC_PROTOCOL.md): the F0 measurement counters (include/openfw_bench_meas.h).
 *   +XREC:DBG        -> +XREC:DBG,LIVE,<rec fields>,<cpu fields>   the running (else the last) recording
 *   +XREC:DBG,REC,i  -> +XREC:DBG,REC,i,<rec fields>               i-th latest finished recording (0 = latest)
 *                       +XREC:ERR,NOENT when there is none (BENCH_MEAS_HIST are kept) */
static void handle_dbg(xrec_ctx_t *ctx, const char *args)
{
    _Static_assert(24u + BENCH_MEAS_LINE_MAX <= XREC_REPLY_MAX, "+XREC:DBG reply must fit XREC_REPLY_MAX");
    char line[XREC_REPLY_MAX + 1u];
    int pos = 0;
    const bench_meas_rec_t *r = &g_bench_meas.cur;
    if (str_starts_with(args, ",PACE")) {
        /* +XREC:DBG,PACE[,<bytes/s>[,<budget us>]]: the sync-while-recording cap (M3 runs it at 24/48/64/96 KB/s) */
        const char *p = args + 5;
        uint32_t rate = 0u, budget = 0u;
        if (*p == ',') {
            p++;
            if (parse_u32_step(&p, &rate) != 0 || rate < 1000u || rate > 1000000u) {
                send_err(ctx, "ARGS");
                return;
            }
            if (*p == ',') {
                p++;
                if (parse_u32_step(&p, &budget) != 0 || budget < 500u || budget > 100000u) {
                    send_err(ctx, "ARGS");
                    return;
                }
            }
        }
        if (*p != '\0') {
            send_err(ctx, "ARGS");
            return;
        }
        xrec_set_rec_pace(ctx, rate, budget);
        const xrec_pace_stats_t *ps = &ctx->pace;
        append_str(line, &pos, (int)sizeof(line), "+XREC:DBG,PACE,rate=");
        append_u32(line, &pos, (int)sizeof(line), ps->rate_bps);
        append_str(line, &pos, (int)sizeof(line), ",budget_us=");
        append_u32(line, &pos, (int)sizeof(line), ps->budget_us);
        append_str(line, &pos, (int)sizeof(line), ",ring_waits=");
        append_u32(line, &pos, (int)sizeof(line), ps->ring_waits);
        append_str(line, &pos, (int)sizeof(line), ",budget_stops=");
        append_u32(line, &pos, (int)sizeof(line), ps->budget_stops);
        append_str(line, &pos, (int)sizeof(line), ",cap_stops=");
        append_u32(line, &pos, (int)sizeof(line), ps->cap_stops);
        append_str(line, &pos, (int)sizeof(line), ",later=");
        append_u32(line, &pos, (int)sizeof(line), ps->later);
        append_str(line, &pos, (int)sizeof(line), ",busy=");
        append_u32(line, &pos, (int)sizeof(line), ps->busy);
        append_str(line, &pos, (int)sizeof(line), ",rec_b=");
        append_u32(line, &pos, (int)sizeof(line), ps->rec_bytes);
        append_str(line, &pos, (int)sizeof(line), "\r\n");
        send_text(ctx, line, pos);
        return;
    }
    if (*args == '\0') {
        append_str(line, &pos, (int)XREC_REPLY_MAX - 1, "+XREC:DBG,LIVE,");
    } else if (str_starts_with(args, ",REC,")) {
        const char *p = args + 5;
        uint32_t i = 0u;
        if (parse_u32_step(&p, &i) != 0 || *p != '\0') {
            send_err(ctx, "ARGS");
            return;
        }
        r = bench_meas_hist(&g_bench_meas, i);
        if (r == 0) {
            send_err(ctx, "NOENT");
            return;
        }
        append_str(line, &pos, (int)XREC_REPLY_MAX - 1, "+XREC:DBG,REC,");
        append_u32(line, &pos, (int)XREC_REPLY_MAX - 1, i);
        append_str(line, &pos, (int)XREC_REPLY_MAX - 1, ",");
    } else {
        send_err(ctx, "ARGS");
        return;
    }
    /* Cap at XREC_REPLY_MAX - 2 before "\r\n" (rec 457 B + ',' + cpu 110 B = 568 B, reply <= 585 B <= 600 B) */
    pos += (int)bench_meas_format_rec(r, ',', &line[pos], (uint32_t)XREC_REPLY_MAX - 1u - (uint32_t)pos);
    if (*args == '\0') {
        append_str(line, &pos, (int)XREC_REPLY_MAX - 1, ",");
        pos += (int)bench_meas_format_cpu(&g_bench_meas, ',', &line[pos], (uint32_t)XREC_REPLY_MAX - 1u - (uint32_t)pos);
    }
    line[pos++] = '\r';
    line[pos++] = '\n';
    send_text(ctx, line, pos);
}
#endif

/* A refused PUT header whose length is known: reply the error now and eat exactly that many payload bytes without
 * parsing them, so binary payload never reaches the line parser (where a "\r+XREC:..." piece would run as a
 * command and long pieces would raise unsolicited ERR,LINE replies). */
static void put_refuse(xrec_ctx_t *ctx, uint32_t chunk_len, const char *err)
{
    send_err(ctx, err);
    ctx->put_active     = 1u;
    ctx->put_discard    = 1u;
    ctx->put_done_valid = 0u;
    ctx->put_len     = (uint16_t)chunk_len;
    ctx->put_got     = 0u;
}

static void try_start_put_header(xrec_ctx_t *ctx)
{
    ctx->rx_line[ctx->rx_len] = '\0';
    ctx->rx_len          = 0u;
    ctx->put_done_valid  = 0u;
    ctx->put_rec_deleted = 0u;

    const char *p = ctx->rx_line + 10; /* after "+XREC:PUT," */
    uint32_t off = 0u, chunk_len = 0u, crc = 0u;
    /* offset and length first: once the payload length is known every later refusal discards the payload */
    if (parse_u32_step(&p, &off) != 0 || *p != ',') {
        send_err(ctx, "ARG");
        return;
    }
    p++;
    if (parse_u32_step(&p, &chunk_len) != 0 || *p != ',' || chunk_len == 0u || chunk_len > XREC_MAX_CHUNK) {
        send_err(ctx, "ARG");
        return;
    }
    p++;
    if (parse_u32_step(&p, &crc) != 0 || *p != ',' || crc > 0xFFFFu) {
        put_refuse(ctx, chunk_len, "ARG");
        return;
    }
    p++;

    uint8_t target = XREC_PUT_NONE;
    char tgt_name[32];
    tgt_name[0] = '\0';
    if (str_eq(p, "OTA")) {
        target = XREC_PUT_OTA;
    } else if (str_eq(p, "EXP")) {
        target = XREC_PUT_EXP;
    } else if (str_starts_with(p, "CAS,")) {
        const char *fname = p + 4;
        uint32_t flen = 0u;
        while (fname[flen] != '\0') {
            flen++;
        }
        if (!is_safe_filename(fname) || flen > 30u) {
            put_refuse(ctx, chunk_len, "NAME");
            return;
        }
        target = XREC_PUT_CAS;
        copy_cstr(tgt_name, (uint32_t)sizeof(tgt_name), fname);
    } else if (str_starts_with(p, "REC,")) {
        /* transcript sidecar next to its recording: only <stem>.cwx, so a recording can never be overwritten */
        if (!is_rec_sidecar_name(p + 4)) {
            put_refuse(ctx, chunk_len, "NAME");
            return;
        }
        target = XREC_PUT_REC;
        copy_cstr(tgt_name, (uint32_t)sizeof(tgt_name), p + 4);
    } else {
        put_refuse(ctx, chunk_len, "ARG");
        return;
    }
    if (target != XREC_PUT_EXP && rec_channels(ctx) != 0u) {
        char reason[24];                         /* F6: card uploads wait; the payload is eaten unparsed */
        int rp = 0;
        append_str(reason, &rp, (int)sizeof(reason), "LATER,");
        append_u32(reason, &rp, (int)sizeof(reason), XREC_LATER_MS);
        reason[rp] = '\0';
        ctx->pace.later++;
        put_refuse(ctx, chunk_len, reason);
        return;
    }

    /* PUT binary buffer shares union storage with GETS staged frame */
    ctx->gets_active    = 0u;
    ctx->gets_staged    = 0u;
    ctx->gets_lookup    = 0u;
    ctx->put_active     = 1u;
    ctx->put_discard    = 0u;
    ctx->put_done_valid = 0u;
    ctx->put_auth_ok    = ctx->auth;
    ctx->put_target     = target;
    copy_cstr(ctx->put_name, (uint32_t)sizeof(ctx->put_name), tgt_name);
    ctx->put_offset  = off;
    ctx->put_len     = (uint16_t)chunk_len;
    ctx->put_crc     = (uint16_t)crc;
    ctx->put_got     = 0u;
}

static void handle_sync(xrec_ctx_t *ctx, const char *args)
{
    const char *p = args;
    uint32_t pending = 0u;
    uint32_t eta_sec = 0u;
    if (parse_u32_step(&p, &pending) != 0) {
        send_err(ctx, "ARGS");
        return;
    }
    if (*p == ',') {
        p++;
        if (parse_u32_step(&p, &eta_sec) != 0) {
            send_err(ctx, "ARGS");
            return;
        }
    }
    if (*p != '\0') {
        send_err(ctx, "ARGS");
        return;
    }
    if (ctx->ops.on_sync_state) {
        ctx->ops.on_sync_state(ctx->user, pending, eta_sec);
    }
    char resp[48];
    int pos = 0;
    append_str(resp, &pos, (int)sizeof(resp), "+XREC:OK,SYNC,");
    append_u32(resp, &pos, (int)sizeof(resp), pending);
    append_str(resp, &pos, (int)sizeof(resp), "\r\n");
    send_text(ctx, resp, pos);
}

static void process_line(xrec_ctx_t *ctx, const char *line)
{
    if (!str_starts_with(line, "+XREC:")) {
        return;
    }
    const char *cmd = line + 6;

    if (str_starts_with(cmd, "PING") && cmd[4] == '\0') {
        handle_ping(ctx);
        return;
    }
    if (str_starts_with(cmd, "PAIR,")) {
        handle_pair(ctx, cmd + 5);
        return;
    }
    if (str_starts_with(cmd, "CHAL") && cmd[4] == '\0') {
        handle_chal(ctx);
        return;
    }
    if (str_starts_with(cmd, "AUTH,")) {
        handle_auth(ctx, cmd + 5);
        return;
    }

    if (!ctx->auth) {
        send_err(ctx, "LOCKED");
        return;
    }

    if (str_starts_with(cmd, "STAT") && cmd[4] == '\0') {
        handle_stat(ctx);
    } else if (str_starts_with(cmd, "RTC") && (cmd[3] == '\0' || cmd[3] == ',')) {
        handle_rtc(ctx, cmd + 3);
    } else if (str_starts_with(cmd, "LS") && (cmd[2] == '\0' || cmd[2] == ',')) {
        handle_ls(ctx, cmd + 2);
    } else if (str_starts_with(cmd, "GETZ,")) {
        handle_getz(ctx, cmd + 5);
    } else if (str_starts_with(cmd, "GETS,")) {
        handle_get_common(ctx, cmd + 5, 1);
    } else if (str_starts_with(cmd, "GET,")) {
        handle_get_common(ctx, cmd + 4, 0);
    } else if (str_starts_with(cmd, "DEL,")) {
        handle_del(ctx, cmd + 4);
    } else if (str_starts_with(cmd, "RECSTART") && (cmd[8] == '\0' || cmd[8] == ',')) {
        handle_recstart(ctx, (cmd[8] == ',') ? (cmd + 9) : 0);
    } else if (str_starts_with(cmd, "RECSTOP") && cmd[7] == '\0') {
        handle_recstop(ctx);
    } else if (str_starts_with(cmd, "REBOOT") && cmd[6] == '\0') {
        static const char ok[] = "+XREC:OK,REBOOT\r\n";
        send_text(ctx, ok, (int)(sizeof(ok) - 1u));
        if (ctx->ops.on_reboot) {
            ctx->ops.on_reboot(ctx->user);
        }
    } else if (str_starts_with(cmd, "DFU") && cmd[3] == '\0') {
        static const char ok[] = "+XREC:OK,DFU\r\n";
        send_text(ctx, ok, (int)(sizeof(ok) - 1u));
        if (ctx->ops.on_dfu) {
            ctx->ops.on_dfu(ctx->user);
        }
    } else if (str_starts_with(cmd, "OTA") && cmd[3] == '\0') {
        handle_ota(ctx);
    } else if (str_starts_with(cmd, "PUTEND") && cmd[6] == '\0') {
        handle_putend(ctx);
    } else if (str_starts_with(cmd, "SYNC,")) {
        handle_sync(ctx, cmd + 5);
    } else if (str_starts_with(cmd, "RUN") && (cmd[3] == '\0' || cmd[3] == ',')) {
        handle_run(ctx, cmd + 3);
    } else if (str_starts_with(cmd, "LOG") && (cmd[3] == '\0' || cmd[3] == ',')) {
        handle_log_cmd(ctx, cmd + 3);
    } else if (str_starts_with(cmd, "DSP") && (cmd[3] == '\0' || cmd[3] == '=' || cmd[3] == ',')) {
        handle_audio_cfg_cmd(ctx, "DSP", cmd + 3, 0u, 0u, 2u);
    } else if (str_starts_with(cmd, "GAIN") && (cmd[4] == '\0' || cmd[4] == '=' || cmd[4] == ',')) {
        handle_audio_cfg_cmd(ctx, "GAIN", cmd + 4, 1u, 0u, 31u);
    } else if (str_starts_with(cmd, "CH") && (cmd[2] == '\0' || cmd[2] == '=' || cmd[2] == ',')) {
        handle_audio_cfg_cmd(ctx, "CH", cmd + 2, 2u, 1u, 2u);
    } else if (str_starts_with(cmd, "VOR") && (cmd[3] == '\0' || cmd[3] == '=' || cmd[3] == ',')) {
        handle_audio_cfg_cmd(ctx, "VOR", cmd + 3, 3u, 0u, 1u);
#if OPENFW_BENCH_MEAS
    } else if (str_starts_with(cmd, "DBG") && (cmd[3] == '\0' || cmd[3] == ',')) {
        handle_dbg(ctx, cmd + 3);
#endif
    } else {
        send_err(ctx, "CMD");
    }
}

void xrec_init(xrec_ctx_t *ctx, exfat_vol_t *vol, const xrec_ops_t *ops, void *user)
{
    if (!ctx) {
        return;
    }
    mem_zero(ctx, sizeof(*ctx));
    ctx->vol  = vol;
    ctx->user = user;
    if (ops) {
        ctx->ops = *ops;
    }
    ctx->pace.rate_bps  = XREC_REC_GETS_RATE_BPS;
    ctx->pace.budget_us = XREC_REC_PASS_BUDGET_US;
}

void xrec_set_rec_pace(xrec_ctx_t *ctx, uint32_t rate_bps, uint32_t budget_us)
{
    if (!ctx) {
        return;
    }
    if (rate_bps != 0u) {
        ctx->pace.rate_bps = rate_bps;
    }
    if (budget_us != 0u) {
        ctx->pace.budget_us = budget_us;
    }
    ctx->pace_live = 0u;                         /* the bucket restarts full at the next pass */
}

void xrec_get_pace_stats(const xrec_ctx_t *ctx, xrec_pace_stats_t *out)
{
    if (ctx && out) {
        *out = ctx->pace;
    }
}

void xrec_set_bound_key(xrec_ctx_t *ctx, const uint8_t key[32])
{
    if (!ctx || !key) {
        return;
    }
    mem_copy(ctx->key, key, 32u);
    ctx->bound = 1u;
}

void xrec_open_pairing(xrec_ctx_t *ctx, const char pin_6digits[6])
{
    if (!ctx || !pin_6digits) {
        return;
    }
    mem_copy(ctx->pair_pin, pin_6digits, 6u);
    ctx->pair_pin[6] = '\0';
    ctx->pair_active = 1u;
    ctx->pair_fails  = 0u;
}

void xrec_close_pairing(xrec_ctx_t *ctx)
{
    if (ctx) {
        ctx->pair_active = 0u;
        mem_zero(ctx->pair_pin, sizeof(ctx->pair_pin));
    }
}

/* Hand the staged upload's writer to the volume (exfat_park_writer): no card I/O. 0 when parked; -1 when nothing is
 * staged or the volume's slot is taken (the writer stays with the context). */
static int park_staged_put(xrec_ctx_t *ctx)
{
    if (ctx->put_stream_mode == XREC_PUT_NONE) {
        return -1;
    }
    const char *dir, *tmp;
    put_stage_loc(ctx->put_stream_mode, &dir, &tmp);
    if (exfat_park_writer(&ctx->put_writer, dir, tmp) != 0) {
        return -1;
    }
    ctx->put_orphan = ctx->put_stream_mode;
    return 0;
}

void xrec_park_staged(xrec_ctx_t *ctx)
{
    if (!ctx || park_staged_put(ctx) != 0) {
        return;
    }
    /* the stream is gone with the link: a later chunk (none comes: the session is dead) starts a new one */
    ctx->put_stream_mode    = XREC_PUT_NONE;
    ctx->put_has_last       = 0u;
    ctx->put_last_mode      = XREC_PUT_NONE;
    ctx->put_tainted        = 0u;
    ctx->put_hdr_len        = 0u;
    ctx->put_written        = 0u;
    ctx->put_stream_name[0] = '\0';
    ctx->put_active         = 0u;
    ctx->put_discard        = 0u;
    ctx->xfer_valid         = 0u;
}

void xrec_on_disconnect(xrec_ctx_t *ctx)
{
    if (!ctx) {
        return;
    }
    if (ctx->put_stream_mode != XREC_PUT_NONE) {
        /* F6: no card write while recording. The writer is parked in the volume, open, with its temp, until the
         * recording stopped (orphan_put_flush); a new link never sees it. */
        if (rec_channels(ctx) == 0u || park_staged_put(ctx) != 0) {
            abort_staged_put(ctx);
        }
    }
    ctx->auth               = 0u;
    ctx->chal_active        = 0u;
    ctx->rx_len             = 0u;
    ctx->rx_overflow        = 0u;
    ctx->gets_active        = 0u;
    ctx->gets_staged        = 0u;
    ctx->gets_z_mode        = 0u;
    ctx->gets_pcm_ch        = 0u;
    ctx->gets_wav_probed    = 1u;
    ctx->gets_is_live       = 0u;
    ctx->gets_req_id        = 0u;
    ctx->ls_active          = 0u;
    xrec_cache_invalidate(ctx);
    ctx->ls_has_dir         = 0u;
    mem_zero(&ctx->ls_pos, sizeof(ctx->ls_pos));
    ctx->gets_lookup        = 0u;
    ctx->put_active         = 0u;
    ctx->put_discard        = 0u;
    ctx->put_done_valid     = 0u;
    ctx->put_rec_deleted    = 0u;
    ctx->put_target         = XREC_PUT_NONE;
    ctx->put_name[0]        = '\0';
    ctx->put_got            = 0u;
    ctx->put_stream_mode    = XREC_PUT_NONE;
    ctx->put_has_last       = 0u;
    ctx->put_last_mode      = XREC_PUT_NONE;
    ctx->put_tainted        = 0u;
    ctx->put_hdr_len        = 0u;
    ctx->put_stream_name[0] = '\0';
    ctx->put_written        = 0u;
    ctx->xfer_valid         = 0u;
}

void xrec_deferred_poll(xrec_ctx_t *ctx)
{
    if (ctx) {
        orphan_put_flush(ctx, 0);
    }
}

void xrec_deferred_flush(xrec_ctx_t *ctx)
{
    if (ctx) {
        orphan_put_flush(ctx, 1);
    }
}

/* Flow control (review STEP10 A5): room for the worst-case reply before running anything that replies. Recorder
 * first (F1): while recording, nothing runs while the recorder has audio blocks pending; the bytes are offered again
 * after the caller polled the recorder. */
static int tx_room(xrec_ctx_t *ctx)
{
    if (ctx->ops.tx_free && ctx->ops.tx_free(ctx->user) < XREC_REPLY_MAX) {
        return 0;
    }
    return !rec_ring_busy(ctx);
}

uint16_t xrec_on_rx(xrec_ctx_t *ctx, const uint8_t *data, uint16_t len)
{
    if (!ctx || !data) {
        return len;
    }
    orphan_put_flush(ctx, 0);
    uint16_t i = 0u;
    while (i < len) {
        if (ctx->put_active && ctx->put_discard) {
            uint16_t need  = (uint16_t)(ctx->put_len - ctx->put_got);
            uint16_t avail = (uint16_t)(len - i);
            uint16_t take  = (avail < need) ? avail : need;
            ctx->put_got = (uint16_t)(ctx->put_got + take);
            i            = (uint16_t)(i + take);
            if (ctx->put_got >= ctx->put_len) {
                ctx->put_active  = 0u;
                ctx->put_discard = 0u;
            }
            continue;
        }
        if (ctx->put_active) {
            uint16_t need  = (uint16_t)(ctx->put_len - ctx->put_got);
            uint16_t avail = (uint16_t)(len - i);
            uint16_t take  = (avail < need) ? avail : need;
            if (take == need && !tx_room(ctx)) {
                take = (uint16_t)(need - 1u);   /* hold the byte that completes the chunk (it sends the PUT reply) */
                if (take == 0u) {
                    return i;
                }
            }
            mem_copy(&ctx->xfer.put_buf[ctx->put_got], &data[i], take);
            ctx->put_got = (uint16_t)(ctx->put_got + take);
            i            = (uint16_t)(i + take);
            if (ctx->put_got >= ctx->put_len) {
                ctx->put_active = 0u;
                handle_put_complete(ctx);
            }
            continue;
        }
        char c = (char)data[i];
        if (((c == '\r' && (ctx->rx_len > 0u || ctx->rx_overflow)) ||
             (c == ':' && !ctx->rx_overflow && ctx->rx_len >= 14u && str_starts_with(ctx->rx_line, "+XREC:PUT,"))) &&
            !tx_room(ctx)) {
            return i;                           /* not consumed: offered again once the TX side drained */
        }
        i++;
        if (c == '\n') {
            continue;
        }
        if (c == '\r') {
            if (ctx->rx_overflow) {
                ctx->rx_overflow = 0u;
                ctx->rx_len      = 0u;
                send_err(ctx, "LINE");
                continue;
            }
            ctx->rx_line[ctx->rx_len] = '\0';
            if (ctx->rx_len > 0u) {
                process_line(ctx, ctx->rx_line);
            }
            ctx->rx_len = 0u;
            continue;
        }
        if (ctx->rx_overflow) {
            continue;
        }
        if (c == ':' && ctx->rx_len >= 14u && str_starts_with(ctx->rx_line, "+XREC:PUT,")) {
            try_start_put_header(ctx);
            continue;
        }
        if (ctx->rx_len < (XREC_RX_LINE_MAX - 1u)) {
            ctx->rx_line[ctx->rx_len++] = c;
        } else {
            ctx->rx_overflow = 1u;
        }
    }
    return i;
}

void xrec_poll(xrec_ctx_t *ctx)
{
    if (!ctx) {
        return;
    }
    orphan_put_flush(ctx, 0);
    if (!ctx->ops.send) {
        return;
    }
    if (ctx->ls_active) {
        xrec_poll_ls(ctx);
        return;
    }
    uint8_t rec_ch = rec_channels(ctx);
    if (rec_ch == 0u) {
        if (ctx->pace_live) {
            xrec_cache_invalidate(ctx);
        }
        ctx->pace_live = 0u;                     /* the next recording starts with a full bucket */
    }
    if ((!ctx->gets_active && !ctx->gets_lookup) || ctx->put_active) {
        return;
    }
    (void)send_later_try; /* kept only if deferred LATER retry is re-introduced; avoid unused warning */
    if (ctx->gets_lookup) {
        if (rec_ring_busy(ctx)) {
            return;
        }
        ctx->walk_t0 = pace_now_us(ctx);
        int lrc = exfat_list_dir_resume(ctx->vol, &ctx->gets_dir, &ctx->gets_find_pos,
                                        gets_lookup_cb, lookup_yield, ctx);
        if (lrc == 2) {
            return;                              /* budget / recorder: the lookup goes on at the next pass */
        }
        int rc = (lrc == 1) ? 0 : -1;
        ctx->gets_lookup = 0u;
        if (rc != 0 || ctx->gets_file.is_dir) {
            send_err(ctx, "NOENT");
            return;
        }
        if (clamp_active_entry(ctx, &ctx->gets_file) != 0) {
            ctx->pace.busy++;
            send_err(ctx, "BUSY");
            return;
        }
        ctx->gets_is_live   = (ctx->ops.file_busy && ctx->ops.file_busy(ctx->user, ctx->gets_file.name) != 0) ? 1u : 0u;
        ctx->gets_pcm_ch    = 0u;
        ctx->gets_pcm_start = 0u;
        ctx->gets_pcm_end   = 0u;
        ctx->gets_wav_probed = (ctx->gets_z_mode && is_wav_filename(ctx->gets_file.name) &&
                                ctx->gets_file.size >= 44u) ? 0u : 1u;
        if (ctx->gets_z_mode && !ctx->gets_is_live) {
            ctx->file_cache.valid      = 1u;
            copy_cstr(ctx->file_cache.name, (uint32_t)sizeof(ctx->file_cache.name), ctx->gets_file.name);
            ctx->file_cache.entry      = ctx->gets_file;
            ctx->file_cache.wav_probed = 0u;
            ctx->file_cache.wav_pcm_ok = 0u;
            ctx->file_cache.wav_ch     = 0u;
            ctx->file_cache.pcm_start  = 0u;
            ctx->file_cache.pcm_end    = 0u;
        }
        gets_begin(ctx);
        return;                                  /* the stream starts at the next pass, with a budget of its own */
    }
    uint32_t pass_t0 = 0u;
    if (rec_ch != 0u) {
        pass_t0 = pace_now_us(ctx);
        pace_refill(ctx, pass_t0);
    }

    while (ctx->gets_active && ctx->gets_rem > 0u) {
        if (!ctx->gets_staged && ctx->gets_z_mode && !ctx->gets_wav_probed) {
            uint32_t probe_len = (ctx->gets_file.size < 512ull) ? (uint32_t)ctx->gets_file.size : 512u;
            if (rec_ch != 0u && probe_len > 0u) {
                if (rec_ring_busy(ctx)) {
                    return;
                }
                if ((uint32_t)(pace_now_us(ctx) - pass_t0) >= eff_rec_budget_us(ctx)) {
                    ctx->pace.budget_stops++;
                    return;
                }
                if (ctx->pace_tokens < probe_len) {
                    ctx->pace.cap_stops++;
                    return;
                }
            }
            uint8_t  hdr[512];
            uint32_t hgot = 0u;
            if (probe_len > 0u && exfat_read_file(ctx->vol, &ctx->gets_file, 0u, hdr, probe_len, &hgot) != 0) {
                ctx->gets_active = 0u;
                ctx->gets_staged = 0u;
                xrec_cache_invalidate(ctx);
                send_err(ctx, "SDIO");
                return;
            }
            if (rec_ch != 0u && hgot > 0u) {
                ctx->pace_tokens -= (hgot < ctx->pace_tokens) ? hgot : ctx->pace_tokens;
                ctx->pace.rec_bytes += hgot;
            }
            uint32_t fsz32 = (ctx->gets_file.size > 0xFFFFFFFFull) ? 0xFFFFFFFFu : (uint32_t)ctx->gets_file.size;
            (void)parse_wav_pcm_bounds(hdr, hgot, fsz32, ctx->gets_is_live,
                                       &ctx->gets_pcm_ch, &ctx->gets_pcm_start, &ctx->gets_pcm_end);
            ctx->gets_wav_probed = 1u;
            if (!ctx->gets_is_live) {
                ctx->file_cache.valid      = 1u;
                copy_cstr(ctx->file_cache.name, (uint32_t)sizeof(ctx->file_cache.name), ctx->gets_file.name);
                ctx->file_cache.entry      = ctx->gets_file;
                ctx->file_cache.wav_probed = 1u;
                ctx->file_cache.wav_pcm_ok = (ctx->gets_pcm_ch != 0u) ? 1u : 0u;
                ctx->file_cache.wav_ch     = ctx->gets_pcm_ch;
                ctx->file_cache.pcm_start  = ctx->gets_pcm_start;
                ctx->file_cache.pcm_end    = ctx->gets_pcm_end;
            }
        }

        if (!ctx->gets_staged) {
            uint32_t want = (ctx->gets_rem < ctx->gets_chunk_max) ? ctx->gets_rem : ctx->gets_chunk_max;
            uint32_t max_off_rem = 0xFFFFFFFFu - ctx->gets_offset;
            if (want > max_off_rem) {
                want = max_off_rem;
            }
            uint8_t pcm_this = 0u;
            if (ctx->gets_z_mode && ctx->gets_pcm_ch != 0u && want > 0u) {
                uint32_t off = ctx->gets_offset;
                uint32_t fb  = (uint32_t)(2u * ctx->gets_pcm_ch);
                if (off < ctx->gets_pcm_start) {
                    uint32_t rem_hdr = ctx->gets_pcm_start - off;
                    if (want > rem_hdr) {
                        want = rem_hdr;
                    }
                } else if (off < ctx->gets_pcm_end) {
                    uint32_t rem_pcm = ctx->gets_pcm_end - off;
                    uint32_t mis     = (off - ctx->gets_pcm_start) % fb;
                    if (mis == 0u && rem_pcm >= fb && want >= fb) {
                        pcm_this = 1u;
                        if (want > rem_pcm) {
                            want = rem_pcm;
                        }
                        if ((off & 511u) != 0u) {
                            uint32_t to_sec = 512u - (off & 511u);
                            if (want > to_sec && to_sec >= fb && (to_sec % fb) == 0u) {
                                want = to_sec;
                            }
                        }
                        want = (want / fb) * fb;
                    } else {
                        if (mis != 0u) {
                            uint32_t to_align = fb - mis;
                            if (want > to_align) {
                                want = to_align;
                            }
                        }
                        if (want > rem_pcm) {
                            want = rem_pcm;
                        }
                    }
                }
            }
            if (rec_ch != 0u && want > 0u) {
                /* recorder first (F1): card reads only with the audio ring drained, within the pass budget, and
                 * within the rate cap (F1b). A frame already staged is still sent (no card access). */
                if (rec_ring_busy(ctx)) {
                    return;
                }
                if ((uint32_t)(pace_now_us(ctx) - pass_t0) >= eff_rec_budget_us(ctx)) {
                    ctx->pace.budget_stops++;
                    return;
                }
                if (ctx->pace_tokens < want) {
                    ctx->pace.cap_stops++;
                    return;
                }
            }
            if (ctx->gets_z_mode) {
                uint8_t  raw[XREC_Z_MAX_BLOCK];
                uint32_t got = 0u;
                if (want > 0u &&
                    exfat_read_file(ctx->vol, &ctx->gets_file, (uint64_t)ctx->gets_offset, raw, want, &got) != 0) {
                    ctx->gets_active = 0u;
                    ctx->gets_staged = 0u;
                    xrec_cache_invalidate(ctx);
                    send_err(ctx, "SDIO");
                    return;
                }
                if (got == 0u) {
                    uint16_t pcm_crc = openfw_crc16_ccitt_false(raw, 0u);
                    (void)xrec_z_pack_frame(ctx->xfer.getz_frame, ctx->gets_req_id, ctx->gets_offset,
                                            0u, 0u, XREC_Z_KIND_END, 0u, pcm_crc);
                    ctx->gets_staged          = 1u;
                    ctx->gets_staged_len      = 0u;
                    ctx->gets_staged_wire_len = 0u;
                    ctx->gets_staged_eof      = 1u;
                } else {
                    uint8_t  enc_ch   = (pcm_this && (got % (uint32_t)(2u * ctx->gets_pcm_ch)) == 0u)
                                            ? ctx->gets_pcm_ch : 0u;
                    uint16_t pcm_crc  = openfw_crc16_ccitt_false(raw, got);
                    uint8_t  kind_hdr = XREC_Z_KIND_RAW;
                    uint8_t  param    = 0u;
                    uint16_t wire_len = xrec_z_encode(raw, (uint16_t)got, enc_ch,
                                                      &ctx->xfer.getz_frame[XREC_Z_HEADER_BYTES],
                                                      &kind_hdr, &param);
                    (void)xrec_z_pack_frame(ctx->xfer.getz_frame, ctx->gets_req_id, ctx->gets_offset,
                                            (uint16_t)got, wire_len, kind_hdr, param, pcm_crc);
                    if (rec_ch != 0u) {
                        ctx->pace_tokens -= (got < ctx->pace_tokens) ? got : ctx->pace_tokens;
                        ctx->pace.rec_bytes += got;
                    }
                    ctx->gets_staged          = 1u;
                    ctx->gets_staged_len      = (uint16_t)got;
                    ctx->gets_staged_wire_len = wire_len;
                    ctx->gets_staged_eof      = (uint8_t)((got >= ctx->gets_rem || got >= max_off_rem) ? 1u : 0u);
                }
            } else {
                uint32_t got = 0u;
                if (want > 0u &&
                    exfat_read_file(ctx->vol, &ctx->gets_file, (uint64_t)ctx->gets_offset,
                                    &ctx->xfer.gets_frame[12], want, &got) != 0) {
                    ctx->gets_active = 0u;
                    ctx->gets_staged = 0u;
                    xrec_cache_invalidate(ctx);
                    send_err(ctx, "SDIO");
                    return;
                }

                uint16_t crc = openfw_crc16_ccitt_false(&ctx->xfer.gets_frame[12], got);
                ctx->xfer.gets_frame[0]  = 'X';
                ctx->xfer.gets_frame[1]  = 'R';
                ctx->xfer.gets_frame[2]  = 'E';
                ctx->xfer.gets_frame[3]  = 'C';
                ctx->xfer.gets_frame[4]  = (uint8_t)(ctx->gets_offset);
                ctx->xfer.gets_frame[5]  = (uint8_t)(ctx->gets_offset >> 8);
                ctx->xfer.gets_frame[6]  = (uint8_t)(ctx->gets_offset >> 16);
                ctx->xfer.gets_frame[7]  = (uint8_t)(ctx->gets_offset >> 24);
                ctx->xfer.gets_frame[8]  = (uint8_t)(got);
                ctx->xfer.gets_frame[9]  = (uint8_t)(got >> 8);
                ctx->xfer.gets_frame[10] = (uint8_t)(crc);
                ctx->xfer.gets_frame[11] = (uint8_t)(crc >> 8);

                if (rec_ch != 0u) {
                    ctx->pace_tokens -= (got < ctx->pace_tokens) ? got : ctx->pace_tokens;
                    ctx->pace.rec_bytes += got;
                }
                ctx->gets_staged          = 1u;
                ctx->gets_staged_len      = (uint16_t)got;
                ctx->gets_staged_wire_len = (uint16_t)got;
                ctx->gets_staged_eof      = (uint8_t)((got < want || got >= ctx->gets_rem ||
                                                      got >= max_off_rem) ? 1u : 0u);
            }
        }

        uint16_t frame_len = (uint16_t)((ctx->gets_z_mode ? XREC_Z_HEADER_BYTES : 12u) + ctx->gets_staged_wire_len);
        uint8_t *frame_ptr = ctx->gets_z_mode ? ctx->xfer.getz_frame : ctx->xfer.gets_frame;
        if (ctx->ops.send(ctx->user, frame_ptr, frame_len) != 0) {
            /* Transport busy/no credits: retain staged frame and retry on next poll */
            return;
        }
        uint32_t sent = ctx->gets_staged_len;
        uint8_t  eof  = ctx->gets_staged_eof;
        ctx->gets_staged  = 0u;
        ctx->gets_offset += sent;
        ctx->gets_rem    -= sent;
#if OPENFW_BENCH_MEAS
        bench_meas_gets(&g_bench_meas, sent);
#endif
        if (sent > 0u) {   /* an empty EOF frame (GETS at/past the end) began no view: leave the shown one alone */
            xfer_progress(ctx, 0u, ctx->gets_offset);
        }
        if (eof || ctx->gets_rem == 0u) {
            ctx->gets_active = 0u;
        }
    }
}
