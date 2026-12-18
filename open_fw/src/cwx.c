/*
 * Smartlink SL6801 OpenFW Streaming Cassini Timed-Word (`CWX1`) Engine
 *
 * SPDX-License-Identifier: MIT
 */
#include "openfw_cwx.h"
#include <stddef.h>

static void mem_zero(void *dst, uint32_t n)
{
    uint8_t *d = (uint8_t *)dst;
    for (uint32_t i = 0u; i < n; i++) {
        d[i] = 0u;
    }
}

static void mem_copy(void *dst, const void *src, uint32_t n)
{
    uint8_t *d       = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    for (uint32_t i = 0u; i < n; i++) {
        d[i] = s[i];
    }
}

static inline uint16_t get_le16(const uint8_t *p)
{
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static inline uint32_t get_le32(const uint8_t *p)
{
    return (uint32_t)p[0]
         | ((uint32_t)p[1] << 8)
         | ((uint32_t)p[2] << 16)
         | ((uint32_t)p[3] << 24);
}

static int stream_read_exact(cwx_stream_t *s, uint32_t offset, void *dst, uint32_t len)
{
    if (!s || !s->read_fn || !dst) {
        return -1;
    }
    if (len == 0u) {
        return 0;
    }
    if (offset > s->file_size || len > (s->file_size - offset)) {
        return -1;
    }

    uint8_t *out = (uint8_t *)dst;
    uint32_t rem = len;
    uint32_t off = offset;

    while (rem > 0u) {
        if (s->cache_len > 0u && off >= s->cache_off && off < (s->cache_off + s->cache_len)) {
            uint32_t in_cache = off - s->cache_off;
            uint32_t avail    = s->cache_len - in_cache;
            uint32_t take     = (rem < avail) ? rem : avail;
            mem_copy(out, &s->cache[in_cache], take);
            out += take;
            off += take;
            rem -= take;
            continue;
        }

        if (rem >= sizeof(s->cache)) {
            uint32_t got = 0u;
            if (s->read_fn(s->user, off, out, rem, &got) != 0 || got != rem) {
                return -1;
            }
            return 0;
        }

        uint32_t chunk = s->file_size - off;
        if (chunk > (uint32_t)sizeof(s->cache)) {
            chunk = (uint32_t)sizeof(s->cache);
        }
        uint32_t got = 0u;
        if (s->read_fn(s->user, off, s->cache, chunk, &got) != 0 || got != chunk) {
            s->cache_len = 0u;
            return -1;
        }
        s->cache_off = off;
        s->cache_len = chunk;
    }
    return 0;
}

int cwx_open(cwx_stream_t *s, cwx_read_fn read_fn, void *user, uint32_t file_size)
{
    if (!s || !read_fn || file_size < CWX_HEADER_SIZE) {
        return -1;
    }

    mem_zero(s, sizeof(*s));
    s->read_fn   = read_fn;
    s->user      = user;
    s->file_size = file_size;

    uint8_t hdr[CWX_HEADER_SIZE];
    if (stream_read_exact(s, 0u, hdr, sizeof(hdr)) != 0) {
        return -1;
    }
    if (hdr[0] != 'C' || hdr[1] != 'W' || hdr[2] != 'X' || hdr[3] != '1') {
        return -1;
    }

    uint16_t version       = get_le16(&hdr[4]);
    uint16_t speaker_count = get_le16(&hdr[6]);
    uint32_t duration_ms   = get_le32(&hdr[8]);
    uint32_t word_count    = get_le32(&hdr[12]);
    uint32_t speakers_off  = get_le32(&hdr[16]);
    uint32_t seek_off      = get_le32(&hdr[20]);
    uint32_t seek_count    = get_le32(&hdr[24]);
    uint32_t words_off     = get_le32(&hdr[28]);

    if (version != 1u || speaker_count > CWX_MAX_SPEAKERS) {
        return -1;
    }
    uint32_t speakers_bytes = (uint32_t)speaker_count * CWX_SPEAKER_SIZE;
    if (speakers_off < CWX_HEADER_SIZE || speakers_off > file_size ||
        speakers_bytes > (file_size - speakers_off)) {
        return -1;
    }
    if (seek_off < (speakers_off + speakers_bytes) || seek_off > file_size ||
        seek_count > ((file_size - seek_off) / CWX_SEEK_SIZE)) {
        return -1;
    }
    uint32_t seek_bytes = seek_count * CWX_SEEK_SIZE;
    if (words_off < (seek_off + seek_bytes) || words_off > file_size) {
        return -1;
    }

    s->speaker_count = speaker_count;
    s->duration_ms   = duration_ms;
    s->word_count    = word_count;
    s->speakers_off  = speakers_off;
    s->seek_off      = seek_off;
    s->seek_count    = seek_count;
    s->words_off     = words_off;
    mem_copy(s->title, &hdr[32], 32u);
    s->title[31] = '\0';

    for (uint16_t i = 0u; i < speaker_count; i++) {
        uint8_t sp_raw[CWX_SPEAKER_SIZE];
        if (stream_read_exact(s, speakers_off + (uint32_t)i * CWX_SPEAKER_SIZE,
                              sp_raw, sizeof(sp_raw)) != 0) {
            return -1;
        }
        s->speakers[i].color_rgb565 = get_le16(&sp_raw[0]);
        s->speakers[i].flags        = sp_raw[2];
        s->speakers[i].reserved     = sp_raw[3];
        mem_copy(s->speakers[i].label, &sp_raw[4], 20u);
        s->speakers[i].label[19] = '\0';
    }

    s->cur_byte_off = s->words_off;
    s->cur_word_idx = 0u;
    return 0;
}

int cwx_seek_ms(cwx_stream_t *s, uint32_t target_ms)
{
    if (!s || !s->read_fn) {
        return -1;
    }
    if (s->word_count == 0u || s->seek_count == 0u) {
        s->cur_byte_off = s->words_off;
        s->cur_word_idx = 0u;
        return 0;
    }

    uint32_t sec = target_ms / 1000u;
    if (sec >= s->seek_count) {
        sec = s->seek_count - 1u;
    }

    uint8_t ent[CWX_SEEK_SIZE];
    if (stream_read_exact(s, s->seek_off + sec * CWX_SEEK_SIZE, ent, sizeof(ent)) != 0) {
        return -1;
    }

    uint32_t rel_off  = get_le32(&ent[0]);
    uint32_t word_idx = get_le32(&ent[4]);
    if (rel_off > (s->file_size - s->words_off) || word_idx > s->word_count) {
        return -1;
    }

    s->cur_byte_off = s->words_off + rel_off;
    s->cur_word_idx = word_idx;
    return 0;
}

int cwx_next_word(cwx_stream_t *s, cwx_word_t *out)
{
    if (!s || !out || !s->read_fn) {
        return -1;
    }
    if (s->cur_word_idx >= s->word_count || (s->file_size - s->cur_byte_off) < 11u) {
        return 0;
    }

    uint8_t whdr[11];
    if (stream_read_exact(s, s->cur_byte_off, whdr, sizeof(whdr)) != 0) {
        return -1;
    }

    uint8_t tlen = whdr[10];
    if ((uint32_t)tlen > (s->file_size - (s->cur_byte_off + 11u))) {
        return -1;
    }

    out->start_ms    = get_le32(&whdr[0]);
    out->end_ms      = get_le32(&whdr[4]);
    out->speaker_idx = whdr[8];
    out->flags       = whdr[9];
    out->word_idx    = s->cur_word_idx;

    uint8_t copy_len;
    if (tlen < CWX_MAX_WORD_TEXT) {
        copy_len = tlen;
        if (copy_len > 0u) {
            if (stream_read_exact(s, s->cur_byte_off + 11u, out->text, copy_len) != 0) {
                return -1;
            }
        }
    } else {
        uint8_t raw[CWX_MAX_WORD_TEXT];
        if (stream_read_exact(s, s->cur_byte_off + 11u, raw, CWX_MAX_WORD_TEXT) != 0) {
            return -1;
        }
        copy_len = (uint8_t)(CWX_MAX_WORD_TEXT - 1u);
        while (copy_len > 0u && (raw[copy_len] & 0xC0u) == 0x80u) {
            copy_len--;
        }
        if (copy_len > 0u) {
            mem_copy(out->text, raw, copy_len);
        }
    }
    out->text_len       = copy_len;
    out->text[copy_len] = '\0';

    s->cur_byte_off += 11u + (uint32_t)tlen;
    s->cur_word_idx++;
    return 1;
}

static void cwx_reverse_words(cwx_word_t *arr, uint32_t lo, uint32_t hi)
{
    while (lo < hi) {
        cwx_word_t tmp = arr[lo];
        arr[lo]        = arr[hi];
        arr[hi]        = tmp;
        lo++;
        hi--;
    }
}

int cwx_read_window(cwx_stream_t *s,
                    uint32_t pos_ms,
                    cwx_word_t *out_words,
                    uint32_t max_words,
                    int *out_active_idx)
{
    if (!s || !out_words || max_words == 0u) {
        return -1;
    }
    if (out_active_idx) {
        *out_active_idx = -1;
    }
    if (s->word_count == 0u) {
        return 0;
    }

    uint32_t seek_ms = (pos_ms > 2000u) ? (pos_ms - 2000u) : 0u;
    if (cwx_seek_ms(s, seek_ms) != 0) {
        return -1;
    }

    uint32_t head       = 0u;
    uint32_t count      = 0u;
    uint32_t after_best = 0u;
    uint32_t lookahead  = (max_words > 2u) ? (max_words / 2u) : 1u;
    int      best_idx   = -1;
    int      best_exact = 0;

    cwx_word_t cur;
    int rc;
    while ((rc = cwx_next_word(s, &cur)) > 0) {
        int is_exact  = (cur.start_ms <= pos_ms && pos_ms < cur.end_ms) ? 1 : 0;
        int take_best = 0;
        if (is_exact) {
            if (!best_exact) {
                take_best = 1;
            }
        } else if (!best_exact && cur.start_ms <= pos_ms) {
            take_best = 1;
        }

        if (count == max_words) {
            if (best_idx == 0 && !take_best) {
                break;
            }
            head++;
            if (head == max_words) {
                head = 0u;
            }
            count--;
            if (best_idx > 0) {
                best_idx--;
            } else if (best_idx == 0) {
                best_idx = -1;
            }
        }

        uint32_t slot = head + count;
        if (slot >= max_words) {
            slot -= max_words;
        }
        out_words[slot] = cur;
        if (take_best) {
            best_idx   = (int)count;
            best_exact = is_exact;
            after_best = 0u;
        } else if (best_idx >= 0) {
            after_best++;
        }
        count++;

        if (best_idx >= 0 && after_best >= lookahead &&
            (count >= max_words || (cur.start_ms > pos_ms && (cur.start_ms - pos_ms) > 2500u))) {
            break;
        }
        if (best_idx < 0 && count >= 1u &&
            (count >= max_words || (cur.start_ms > pos_ms && (cur.start_ms - pos_ms) > 5000u))) {
            break;
        }
    }
    if (rc < 0) {
        return -1;
    }

    /* Unwrap circular buffer in-place via 3 reversals when head rotated */
    if (head != 0u && count > 1u) {
        cwx_reverse_words(out_words, 0u, head - 1u);
        cwx_reverse_words(out_words, head, count - 1u);
        cwx_reverse_words(out_words, 0u, count - 1u);
    }

    if (out_active_idx) {
        *out_active_idx = (best_idx >= 0) ? best_idx : ((count > 0u) ? 0 : -1);
    }
    return (int)count;
}

const char *cwx_speaker_label(const cwx_stream_t *s, uint8_t speaker_idx)
{
    if (!s || speaker_idx >= s->speaker_count || s->speakers[speaker_idx].label[0] == '\0') {
        return "Speaker";
    }
    return s->speakers[speaker_idx].label;
}

uint16_t cwx_speaker_color(const cwx_stream_t *s, uint8_t speaker_idx)
{
    if (!s || speaker_idx >= s->speaker_count) {
        return 0xFFFFu; /* White fallback */
    }
    return s->speakers[speaker_idx].color_rgb565;
}

/* =========================================================================
 * Streaming Deterministic Transcript Line Paginator (160x80 Teleprompter)
 * ========================================================================= */

/* Exact integer pixel advances for ui_font_md (Noto Sans Medium 14px, U+0020..U+007E).
 * Verified glyph-for-glyph against ui_font_md in test_ui_render.c. */
static const uint8_t k_font_md_adv[95] = {
     4u,  4u,  6u,  9u,  8u, 12u, 10u,  3u,  4u,  4u,  8u,  8u,  4u,  5u,  4u,  5u,
     8u,  8u,  8u,  8u,  8u,  8u,  8u,  8u,  8u,  8u,  4u,  4u,  8u,  8u,  8u,  6u,
    13u,  9u,  9u,  9u, 10u,  8u,  7u, 10u, 10u,  5u,  4u,  9u,  8u, 13u, 11u, 11u,
     9u, 11u,  9u,  8u,  8u, 10u,  9u, 13u,  9u,  8u,  8u,  5u,  5u,  5u,  8u,  6u,
     4u,  8u,  9u,  7u,  9u,  8u,  5u,  9u,  9u,  4u,  4u,  8u,  4u, 13u,  9u,  9u,
     9u,  9u,  6u,  7u,  5u,  9u,  7u, 11u,  8u,  7u,  7u,  5u,  8u,  5u,  8u,
};

uint32_t cwx_measure_md_px(const char *s, uint32_t len)
{
    if (!s || len == 0u) {
        return 0u;
    }
    uint32_t w = 0u;
    uint32_t i = 0u;
    while (i < len && s[i] != '\0') {
        uint8_t c = (uint8_t)s[i];
        if (c >= 0x20u && c <= 0x7Eu) {
            w += k_font_md_adv[c - 0x20u];
            i++;
        } else if (c < 0x80u) {
            i++;
        } else {
            /* Step over multi-byte UTF-8 sequence as one glyph (~9px fallback) */
            uint32_t step = 1u;
            if ((c & 0xE0u) == 0xC0u)      step = 2u;
            else if ((c & 0xF0u) == 0xE0u) step = 3u;
            else if ((c & 0xF8u) == 0xF0u) step = 4u;
            w += 9u;
            i = (i + step <= len) ? (i + step) : len;
        }
    }
    return w;
}

static void cwx_str_copy_cap(char *dst, uint32_t cap, const char *src)
{
    if (!dst || cap == 0u) return;
    uint32_t i = 0u;
    while (src && src[i] != '\0' && (i + 1u) < cap) {
        dst[i] = src[i];
        i++;
    }
    dst[i] = '\0';
}

static int tr_pull_word(cwx_tr_pager_t *p, cwx_word_t *out)
{
    if (p->has_pending) {
        *out           = p->pending_word;
        p->has_pending = 0;
        return 1;
    }
    if (p->at_eof || !p->cwx) {
        return 0;
    }
    int rc = cwx_next_word(p->cwx, out);
    if (rc <= 0) {
        p->at_eof = 1u;
        return 0;
    }
    return 1;
}

static int tr_wrap_next_line(cwx_tr_pager_t *p, cwx_tr_line_t *ln)
{
    cwx_word_t w;
    if (!tr_pull_word(p, &w)) {
        return 0;
    }

    mem_zero(ln, sizeof(*ln));
    ln->line_id        = p->next_line_id++;
    ln->first_word_idx = w.word_idx;
    ln->start_ms       = w.start_ms;
    ln->end_ms         = w.end_ms;
    ln->speaker_idx    = w.speaker_idx;
    ln->speaker_color  = cwx_speaker_color(p->cwx, w.speaker_idx);
    ln->turn_start     = ((w.flags & CWX_FLAG_TURN_START) != 0u ||
                          !p->has_prev_word ||
                          w.speaker_idx != p->prev_word_spk) ? 1u : 0u;

    uint32_t cur_px = 0u;
    const uint32_t sp_px = k_font_md_adv[0]; /* ' ' = 4 px */

    for (;;) {
        uint32_t wlen = (uint32_t)w.text_len;
        uint32_t wpx  = cwx_measure_md_px(w.text, wlen);
        uint32_t need_sp = (ln->word_count > 0u) ? 1u : 0u;
        if (!need_sp) ln->overwide = wpx > p->max_w_px;

        if (ln->word_count > 0u) {
            int spk_break = ((w.flags & CWX_FLAG_TURN_START) != 0u ||
                             w.speaker_idx != ln->speaker_idx);
            if (spk_break ||
                ln->word_count >= CWX_TR_MAX_WPL ||
                (uint32_t)ln->text_len + need_sp + wlen >= CWX_TR_LINE_CAP ||
                cur_px + (need_sp ? sp_px : 0u) + wpx > (uint32_t)p->max_w_px) {
                p->pending_word = w;
                p->has_pending  = 1;
                break;
            }
        }

        if (need_sp) {
            ln->text[ln->text_len++] = ' ';
            cur_px += sp_px;
        }
        uint8_t off = ln->text_len;
        uint32_t copy_n = wlen;
        if (off + copy_n >= CWX_TR_LINE_CAP) {
            copy_n = (CWX_TR_LINE_CAP - 1u) - off;
        }
        if (copy_n > 0u) {
            mem_copy(&ln->text[off], w.text, copy_n);
            ln->text_len = (uint8_t)(off + copy_n);
        }
        ln->text[ln->text_len] = '\0';

        cwx_tr_wspan_t *ws = &ln->words[ln->word_count++];
        ws->start_ms = w.start_ms;
        ws->end_ms   = w.end_ms;
        ws->char_off = off;
        ws->char_len = (uint8_t)copy_n;

        if (w.end_ms > ln->end_ms) {
            ln->end_ms = w.end_ms;
        }
        cur_px += wpx;
        p->prev_word_spk = w.speaker_idx;
        p->has_prev_word = 1u;

        if (!tr_pull_word(p, &w)) {
            break;
        }
    }
    return 1;
}

static void tr_push_line(cwx_tr_pager_t *p, const cwx_tr_line_t *ln)
{
    if (p->count == CWX_TR_BUF_LINES) {
        if (p->lines[0].word_count > 0u) {
            p->anchor_prev_end_ms = p->lines[0].end_ms;
        }
        for (uint32_t i = 1u; i < CWX_TR_BUF_LINES; i++) {
            p->lines[i - 1u] = p->lines[i];
        }
        p->lines[CWX_TR_BUF_LINES - 1u] = *ln;
    } else {
        p->lines[p->count++] = *ln;
    }
}

static uint32_t tr_find_prev_word_bounds(cwx_stream_t *s, uint32_t first_word_idx,
                                         uint32_t max_ms, uint32_t *out_prev_start)
{
    if (out_prev_start) {
        *out_prev_start = 0u;
    }
    if (!s || first_word_idx == 0u || s->seek_count == 0u) {
        return 0u;
    }
    uint32_t saved_off = s->cur_byte_off;
    uint32_t saved_idx = s->cur_word_idx;

    uint32_t hi_sec = max_ms / 1000u;
    if (hi_sec >= s->seek_count) {
        hi_sec = s->seek_count - 1u;
    }
    uint32_t lo = 0u;
    uint32_t hi = hi_sec;
    uint32_t best_rel = 0u;
    uint32_t best_idx = 0u;
    while (lo <= hi) {
        uint32_t mid = lo + (hi - lo) / 2u;
        uint8_t ent[CWX_SEEK_SIZE];
        if (stream_read_exact(s, s->seek_off + mid * CWX_SEEK_SIZE, ent, sizeof(ent)) != 0) {
            s->cur_byte_off = saved_off;
            s->cur_word_idx = saved_idx;
            return 0u;
        }
        uint32_t widx = get_le32(&ent[4]);
        if (widx < first_word_idx) {
            best_rel = get_le32(&ent[0]);
            best_idx = widx;
            lo = mid + 1u;
        } else if (mid == 0u) {
            break;
        } else {
            hi = mid - 1u;
        }
    }

    uint32_t prev_start = 0u;
    uint32_t prev_end   = 0u;
    if (best_idx < first_word_idx && best_rel <= (s->file_size - s->words_off)) {
        s->cur_byte_off = s->words_off + best_rel;
        s->cur_word_idx = best_idx;
        cwx_word_t w;
        while (s->cur_word_idx < first_word_idx && cwx_next_word(s, &w) > 0) {
            prev_start = w.start_ms;
            prev_end   = w.end_ms;
        }
    }
    s->cur_byte_off = saved_off;
    s->cur_word_idx = saved_idx;
    if (out_prev_start) {
        *out_prev_start = prev_start;
    }
    return prev_end;
}

static int tr_find_active(const cwx_tr_pager_t *p, uint32_t pos_ms, int *out_line, int *out_word)
{
    int best_l = -1;
    int best_w = -1;

    for (uint32_t li = 0u; li < p->count; li++) {
        const cwx_tr_line_t *ln = &p->lines[li];
        for (uint8_t wi = 0u; wi < ln->word_count; wi++) {
            const cwx_tr_wspan_t *ws = &ln->words[wi];
            if (ws->start_ms <= pos_ms && pos_ms < ws->end_ms) {
                *out_line = (int)li;
                *out_word = (int)wi;
                return 1; /* exact speaking match */
            }
            if (ws->start_ms <= pos_ms) {
                best_l = (int)li;
                best_w = (int)wi;
            }
        }
    }

    if (best_l >= 0) {
        *out_line = best_l;
        *out_word = best_w;
        return 0; /* latest spoken word before pos_ms */
    }
    *out_line = 0;
    *out_word = -1; /* pos_ms precedes first word */
    return -1;
}

static int tr_begin_anchor(cwx_tr_pager_t *p, uint32_t pos_ms)
{
    p->count         = 0u;
    p->at_eof        = 0u;
    p->has_pending   = 0;
    p->has_prev_word = 0u;
    p->prev_word_spk = 0u;

    /* For short transcripts or near start of file, wrap cleanly from word 0 for
     * exact global line IDs; otherwise anchor 12 s before pos_ms. */
    uint32_t seek_ms = (pos_ms <= 20000u || p->cwx->word_count <= 320u)
                     ? 0u
                     : (pos_ms - 12000u);
    if (cwx_seek_ms(p->cwx, seek_ms) != 0) {
        return -1;
    }
    /* Each seek entry names the first word ending at or after this
     * second. The previous word therefore ended no later than this.
     * A conservative bound can cause one extra reanchor on rewind, but
     * needs no second search through the SD index during playback.
     * tr_push_line replaces it as soon as the first line rolls off. */
    p->anchor_prev_end_ms = seek_ms / 1000u * 1000u;
    p->last_pos_ms = pos_ms;
    p->anchoring = 1u;

    /* Advance next_line_id by a large jump on reanchor so UI snaps cleanly
     * instead of animating across unrelated seek targets. */
    if (p->initialized) {
        p->next_line_id += 1000;
    } else {
        p->next_line_id = 0;
    }

    return 0;
}

void cwx_tr_pager_init(cwx_tr_pager_t *p, cwx_stream_t *cwx, uint16_t max_w_px)
{
    if (!p) return;
    mem_zero(p, sizeof(*p));
    p->cwx      = cwx;
    p->max_w_px = (max_w_px >= 40u) ? max_w_px : (uint16_t)CWX_TR_MAX_LINE_W;
}

int cwx_tr_pager_update(cwx_tr_pager_t *p, uint32_t pos_ms, int paused, cwx_tr_view_t *out)
{
    return cwx_tr_pager_poll(p, pos_ms, paused, CWX_TR_SYNC, out);
}

int cwx_tr_pager_poll(cwx_tr_pager_t *p, uint32_t pos_ms, int paused, cwx_tr_io_t io, cwx_tr_view_t *out)
{
    if (!p || !p->cwx || !out) {
        return -1;
    }
    mem_zero(out, sizeof(*out));
    for (uint32_t i = 0u; i < CWX_TR_VIEW_LINES; i++) {
        out->lines[i].line_id = -1;
    }
    out->active_slot = -1;
    out->top_line_id = -1;

    if (p->cwx->word_count == 0u) {
        return 0;
    }

    uint32_t cache = p->cwx->cache_off;
    int need_reanchor = !p->initialized || (!p->count && (!p->at_eof || pos_ms < p->last_pos_ms));
    if (!p->anchoring && !need_reanchor && p->count) {
        if (pos_ms < p->lines[0].start_ms && p->lines[0].first_word_idx > 0u &&
            (pos_ms <= p->anchor_prev_end_ms ||
             (pos_ms < p->last_pos_ms && pos_ms - p->anchor_prev_end_ms <= 11000u))) {
            need_reanchor = 1;
        } else if (p->lines[0].first_word_idx > 0u &&
                   p->count >= 2u &&
                   pos_ms < p->lines[1].start_ms &&
                   p->last_pos_ms >= p->lines[1].start_ms) {
            need_reanchor = 1;
        } else if (!p->at_eof && p->cwx->seek_count &&
                   pos_ms > p->lines[p->count - 1u].end_ms &&
                   (pos_ms - p->lines[p->count - 1u].end_ms) > 8000u) {
            /* With no index a seek restarts at word zero. Keep the
             * current window and scan forward in paced batches instead. */
            need_reanchor = 1;
        }
    }

    /* A pause or silent seek needs the requested position immediately.
     * Discard partial work if it was for a different playhead. */
    if (p->anchoring && io == CWX_TR_SYNC && pos_ms != p->last_pos_ms) {
        p->anchoring = 0u;
        need_reanchor = 1;
    }
    if (need_reanchor && !p->anchoring) {
        if (io == CWX_TR_CACHED) return CWX_TR_WAIT;
        if (tr_begin_anchor(p, pos_ms) != 0) return -1;
    }
    /* Finish the current target even if the playhead moves between polls.
     * Restarting on every tick can starve the display during a long seek. */
    if (p->anchoring) pos_ms = p->last_pos_ms;
    int act_l = 0, act_w = -1;
    tr_find_active(p, pos_ms, &act_l, &act_w);
    while (!p->at_eof && (((int)p->count - 1 - act_l) < 4 ||
           (p->anchoring && (p->count < 6u || p->lines[p->count - 1u].start_ms < pos_ms)))) {
        if (io == CWX_TR_CACHED || (io == CWX_TR_PACED && cache != p->cwx->cache_off)) {
            if (p->anchoring) return CWX_TR_WAIT;
            break; /* allow highlighting of already cached words */
        }
        cwx_tr_line_t ln;
        if (!tr_wrap_next_line(p, &ln)) {
            break;
        }
        tr_push_line(p, &ln);
        tr_find_active(p, pos_ms, &act_l, &act_w);
    }
    if (p->anchoring) {
        if (io == CWX_TR_SYNC && p->count && p->lines[0].first_word_idx && pos_ms < p->lines[0].start_ms) {
            p->anchor_prev_end_ms = tr_find_prev_word_bounds(p->cwx, p->lines[0].first_word_idx,
                                                              p->anchor_prev_end_ms, NULL);
        }
        p->anchoring = 0u;
        p->initialized = 1u;
    }
    p->last_pos_ms = pos_ms;
    if (!p->count) return 0;

    /* Choose top visible line index (maps to out->lines[1]):
     *  - Row 0 = previous line, Row 1 = active line, Rows 2..3 = next 2 lines
     *  - Clamped at start (act_l == 0 -> top = 0) and end (at_eof -> fill all 4 rows) */
    int top_i = (act_l > 0) ? (act_l - 1) : 0;
    if (p->at_eof) {
        int max_top = ((int)p->count > 4) ? ((int)p->count - 4) : 0;
        if (top_i > max_top) {
            top_i = max_top;
        }
    } else if (top_i > (int)p->count - 1) {
        top_i = (int)p->count - 1;
    }
    if (top_i < 0) top_i = 0;

    /* Copy 6-slot window: [0]=above, [1..4]=visible rows, [5]=below */
    for (uint32_t s = 0u; s < CWX_TR_VIEW_LINES; s++) {
        int idx = top_i - 1 + (int)s;
        if (idx >= 0 && idx < (int)p->count) {
            const cwx_tr_line_t *src = &p->lines[idx];
            out->lines[s].line_id       = src->line_id;
            out->lines[s].speaker_color = src->speaker_color;
            out->lines[s].speaker_idx   = src->speaker_idx;
            out->lines[s].turn_start    = src->turn_start;
            out->lines[s].overwide      = src->overwide;
            cwx_str_copy_cap(out->lines[s].text, CWX_TR_LINE_CAP, src->text);
        }
    }

    out->top_line_id = out->lines[1].line_id;
    int slot = act_l - top_i + 1;
    if (slot < 1) slot = 1;
    if (slot > 4) slot = 4;
    out->active_slot = (int8_t)slot;

    const cwx_tr_line_t *aln = &p->lines[act_l];
    out->speaker_idx   = aln->speaker_idx;
    out->speaker_color = aln->speaker_color;
    cwx_str_copy_cap(out->speaker_name, (uint32_t)sizeof(out->speaker_name),
                     cwx_speaker_label(p->cwx, aln->speaker_idx));

    if (act_w >= 0 && act_w < (int)aln->word_count) {
        const cwx_tr_wspan_t *ws = &aln->words[act_w];
        out->spoken_len = (uint8_t)(ws->char_off + ws->char_len);
        /* Keep word pill lit during active word and brief inter-word gaps (<= 320 ms),
         * or while paused so user sees exact resume position; hide during longer silences. */
        int speaking = (pos_ms >= ws->start_ms &&
                        (pos_ms <= ws->end_ms || (pos_ms - ws->end_ms) <= 320u)) ? 1 : 0;
        if (speaking || paused) {
            out->word_start = ws->char_off;
            out->word_len   = ws->char_len;
        }
    } else {
        /* Before first word: show entire first line as upcoming */
        out->spoken_len = 0u;
        out->word_start = 0u;
        out->word_len   = 0u;
    }

    return 1;
}

/* The Music browser, playback, Settings headset probe and USB experiment runner
 * are mutually exclusive. Display data supersedes undumped experiment output.
 * The two IPC copies obey the exact same ownership as their ui_model_t slots.
 * The display copy survives slot release for LVGL animation/late invalidation. */
uint8_t *cwr_page(unsigned page)
{
#if defined(OPENFW_HOST_MMIO) || !defined(__arm__)
    static uint8_t g_exp_out[16384] __attribute__((aligned(4)));
#else
    extern uint8_t g_exp_out[16384];
#endif
    _Static_assert(CWR_IO * CWR_PAGE_BYTES + CWR_IO_BYTES <= sizeof(g_exp_out), "display pages exceed output area");
    return g_exp_out + page * CWR_PAGE_BYTES;
}

int cwr_open(cwr_pager_t *p, cwx_stream_t *s)
{
    uint8_t tail[16];
    if (s->file_size < 16 || !s->word_count ||
        stream_read_exact(s, s->file_size - 16, tail, 16) ||
        get_le32(tail) != 0x31525743u || get_le32(tail + 12) != s->word_count) return 0;
    p->base = get_le32(tail + 4);
    p->count = get_le32(tail + 8);
    if (!p->count || p->count > (s->file_size - 16) / 8) return 0;
    p->index = s->file_size - 16 - 8 * p->count;
    if (p->base < s->words_off || p->base >= p->index ||
        s->word_count > (p->base - s->words_off) / 11 ||
        p->count > (p->index - p->base) / 19) return 0;
    p->stream = s;
    p->active = p->hi = 0;
    for (unsigned i = 0; i < CWX_TR_VIEW_LINES; i++) p->rows[i].line_id = -1;
    return 1;
}

static int cwr_unpack(const uint8_t *src, unsigned len, uint8_t *dst)
{
    unsigned out = 0;
    while (len) {
        unsigned tag = *src++, n = 1 + (tag & 127);
        len--;
        if (n > CWR_ROW_BYTES - out) return -1;
        if (tag & 128) {
            mem_zero(dst + out, n);
        } else {
            if (n > len) return -1;
            mem_copy(dst + out, src, n);
            src += n;
            len -= n;
        }
        out += n;
    }
    return out == CWR_ROW_BYTES ? 0 : -1;
}

static int cwr_load(cwr_pager_t *p, unsigned id)
{
    uint8_t entry[16];
    int last = id + 1 == p->count;
    if (stream_read_exact(p->stream, p->index + id * 8, entry, last ? 8 : 16)) return -1;
    unsigned start = get_le32(entry + 4);
    unsigned limit = p->index - p->base;
    unsigned end = last ? limit : get_le32(entry + 12);
    if (end > limit || start >= end || end - start < 14 || end - start > sizeof(p->record)) return -1;
    uint8_t *r = p->record;
    /* Preserve stream_read_exact's 512-byte index cache across sequential rows. */
    uint32_t got = 0;
    if (p->stream->read_fn(p->stream->user, p->base + start, r, end - start, &got) ||
        got != end - start) return -1;
    unsigned slot = id % CWX_TR_VIEW_LINES;
    struct cwr_row *l = &p->rows[slot];
    l->line_id = (int32_t)id;
    l->speaker_idx = r[0];
    l->turn_start = r[1];
    l->word_count = r[2];
    l->start_ms = get_le32(entry);
    l->end_ms = last ? UINT32_MAX : get_le32(entry + 8); /* next line's start */
    unsigned hdr = 4 + 10 * l->word_count;
    if (!l->word_count || l->word_count > CWX_TR_MAX_WPL || hdr >= end - start ||
        l->speaker_idx >= p->stream->speaker_count || l->turn_start > 1 || r[3] ||
        get_le32(r + 4) != l->start_ms) return -1;
    for (unsigned i = 0; i < l->word_count; i++) {
        uint8_t *w = r + 4 + 10 * i;
        cwx_tr_wspan_t *sp = &l->words[i];
        sp->start_ms = get_le32(w);
        sp->end_ms = get_le32(w + 4);
        sp->char_off = w[8];
        sp->char_len = w[9] - w[8];
        if (w[8] >= w[9] || w[9] > 150 || sp->start_ms > sp->end_ms ||
            sp->start_ms > l->end_ms || (i && sp->start_ms < l->words[i-1].start_ms)) return -1;
    }
    return cwr_unpack(r + hdr, end - start - hdr, cwr_page(CWR_PLAYER) + slot * CWR_ROW_BYTES);
}

/* Index lookup only on seek. Normal playback advances from the cached next timestamp. */
static int cwr_find(cwr_pager_t *p, uint32_t ms, int can_read)
{
    for (unsigned i = 0; i < CWX_TR_VIEW_LINES; i++) {
        struct cwr_row *l = &p->rows[i];
        if (l->line_id < 0) continue;
        unsigned id = (unsigned)l->line_id;
        if ((!id || ms >= l->start_ms) && (ms < l->end_ms || id + 1 == p->count)) {
            p->active = id;
            p->hi = 0;
            return 1;
        }
    }
    if (!can_read) return 0;
    if (!ms) {
        p->active = p->hi = 0;
        return 1;
    }
    /* A seek through a large book must not run a chain of random SD reads in
     * one player iteration. Finish each target even during continuous scrubbing,
     * then pick up the latest position. Restarting on motion can starve the UI. */
    if (!p->hi) {
        p->lo = 0;
        p->hi = p->count;
        p->target = ms;
    }
    int read_index = 0;
    while (p->lo + 1 < p->hi) {
        unsigned mid = (p->lo + p->hi) / 2;
        unsigned offset = p->index + mid * 8;
        cwx_stream_t *s = p->stream;
        if (offset < s->cache_off || offset + 4 > s->cache_off + s->cache_len) {
            if (read_index) return 0;
            read_index = 1;
        }
        uint8_t t[4];
        if (stream_read_exact(s, offset, t, 4)) return -1;
        if (get_le32(t) <= p->target) p->lo = mid;
        else p->hi = mid;
    }
    p->active = p->lo;
    p->hi = 0;
    return 1;
}

int cwr_update(cwr_pager_t *p, uint32_t ms, int paused, int can_read, cwx_tr_view_t *v)
{
    int found = cwr_find(p, ms, can_read);
    if (found <= 0) return found;
    unsigned id = p->active;
    unsigned top = id ? id - 1 : 0;
    unsigned max_top = p->count > 4 ? p->count - 4 : 0;
    if (top > max_top) top = max_top;
    mem_zero(v, sizeof(*v));
    v->top_line_id = (int32_t)top;
    v->active_slot = (int8_t)(id - top + 1);
    /* At most one new mask per poll. Prefer the current line on cold starts. */
    for (int i = -1; i < (int)CWX_TR_VIEW_LINES; i++) {
        int32_t n = i < 0 ? (int32_t)id : (int32_t)top + i - 1;
        if (i >= 0) v->lines[i].line_id = -1;
        if (n < 0 || (unsigned)n >= p->count) continue;
        struct cwr_row *l = &p->rows[(unsigned)n % CWX_TR_VIEW_LINES];
        if (l->line_id != n) {
            if (!can_read) {
                if (i < 0) return 0;
                continue;
            }
            if (cwr_load(p, (unsigned)n)) return -1;
            can_read = 0;
        }
        if (i < 0) continue;
        cwx_tr_slot_t *dst = &v->lines[i];
        dst->line_id = n;
        dst->speaker_idx = l->speaker_idx;
        dst->speaker_color = cwx_speaker_color(p->stream, l->speaker_idx);
        dst->turn_start = l->turn_start;
        dst->geometry.count = l->word_count;
        for (unsigned j = 0; j < l->word_count; j++) {
            cwx_tr_wspan_t *w = &l->words[j];
            dst->geometry.spans[j][0] = w->char_off;
            dst->geometry.spans[j][1] = w->char_off + w->char_len;
            if (n == (int32_t)id && ms >= w->start_ms) {
                v->spoken_len = (uint8_t)(j + 1);
                v->word_start = w->char_off;
                v->word_len = paused || ms <= w->end_ms || ms - w->end_ms <= 320 ? w->char_len : 0;
            }
        }
    }
    v->speaker_idx = v->lines[v->active_slot].speaker_idx;
    v->speaker_color = v->lines[v->active_slot].speaker_color;
    cwx_str_copy_cap(v->speaker_name, sizeof(v->speaker_name), cwx_speaker_label(p->stream, v->speaker_idx));
    return 1;
}
