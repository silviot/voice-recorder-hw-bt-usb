/* CPU0 file-browser audio probes. SPDX-License-Identifier: MIT */
#include "openfw_media_probe.h"
#include "openfw_browse_filter.h"
#include "openfw_wav.h"
#include "openfw_mp3.h"
#include "openfw_m4a.h"

typedef struct {
    const exfat_vol_t *vol;
    const exfat_entry_t *entry;
} media_reader_t;

static int read_at(void *user, uint64_t offset, uint8_t *dst, uint32_t len, uint32_t *got)
{
    const media_reader_t *reader = user;
    return exfat_read_file(reader->vol, reader->entry, offset, dst, len, got);
}

static int is_wave(const uint8_t *hdr)
{
    return hdr[0] == 'R' && hdr[1] == 'I' && hdr[2] == 'F' && hdr[3] == 'F' &&
           hdr[8] == 'W' && hdr[9] == 'A' && hdr[10] == 'V' && hdr[11] == 'E';
}

static void set_metadata(ui_file_entry_t *dst, uint32_t ms, unsigned channels, int exact)
{
    dst->duration_sec = (ms + 500u) / 1000u;
    dst->channels = channels ? (uint8_t)channels : 1u;
    dst->duration_known = exact ? 1u : 0u;
}

void media_read_metadata(const exfat_vol_t *vol, const exfat_entry_t *entry, ui_file_entry_t *dst)
{
    dst->channels       = 1u;
    dst->duration_sec   = 0u;
    dst->duration_known = 0u;

    /* Fast path: parse standard WAV headers within the first 512 B sector.
     * Fall back to scanning RIFF chunks up to 4096 B or probing M4A/MP3 streams with the same scratch buffer. */
    uint8_t hdr[512];
    uint32_t got = 0u;
    if (entry->size < 24u ||
        exfat_read_file(vol, entry, 0u, hdr,
                        (entry->size < sizeof(hdr)) ? (uint32_t)entry->size : (uint32_t)sizeof(hdr), &got) != 0 ||
        got < 24u) {
        return;
    }
    if (got >= 44u) {
        wav_stream_info_t wi;
        if (wav_parse_stream(hdr, got, &wi) == 0) {
            set_metadata(dst, wi.duration_ms, wi.channels, 1);
            return;
        }
    }
    if (is_wave(hdr) && entry->size > 512u) {
        wav_stream_info_t wi;
        uint8_t synth[68];
        for (uint32_t i = 0u; i < 12u; i++) {
            synth[i] = hdr[i];
        }
        uint32_t spos      = 12u;
        int      have_fmt  = 0;
        int      have_data = 0;
        uint64_t pos       = 12ull;
        uint64_t lim       = (entry->size > 4096ull) ? 4096ull : entry->size;
        for (int ch = 0; ch < 32 && pos + 8ull <= lim; ch++) {
            uint8_t chdr[8];
            uint32_t cg = 0u;
            if (exfat_read_file(vol, entry, pos, chdr, 8u, &cg) != 0 || cg != 8u) {
                break;
            }
            uint32_t csize = (uint32_t)chdr[4] | ((uint32_t)chdr[5] << 8) |
                             ((uint32_t)chdr[6] << 16) | ((uint32_t)chdr[7] << 24);
            if (!have_fmt && chdr[0] == 'f' && chdr[1] == 'm' && chdr[2] == 't' && chdr[3] == ' ') {
                if (csize < 16u || pos + 8ull + (uint64_t)csize > entry->size) {
                    break;
                }
                uint32_t cp  = (csize > 24u) ? 24u : csize;
                uint32_t pad = cp & 1u;
                if (spos + 8u + cp + pad > (uint32_t)sizeof(synth)) {
                    break;
                }
                for (uint32_t i = 0u; i < 4u; i++) synth[spos + i] = chdr[i];
                synth[spos + 4u] = (uint8_t)cp;
                synth[spos + 5u] = (uint8_t)(cp >> 8);
                synth[spos + 6u] = (uint8_t)(cp >> 16);
                synth[spos + 7u] = (uint8_t)(cp >> 24);
                if (exfat_read_file(vol, entry, pos + 8ull, synth + spos + 8u, cp, &cg) != 0 ||
                    cg != cp) {
                    break;
                }
                if (pad) {
                    synth[spos + 8u + cp] = 0u;
                }
                spos     += 8u + cp + pad;
                have_fmt  = 1;
            } else if (!have_data && chdr[0] == 'd' && chdr[1] == 'a' && chdr[2] == 't' && chdr[3] == 'a') {
                if (spos + 8u > (uint32_t)sizeof(synth)) {
                    break;
                }
                for (uint32_t i = 0u; i < 8u; i++) synth[spos + i] = chdr[i];
                spos     += 8u;
                have_data = 1;
                break;
            } else if (chdr[0] == 'f' && chdr[1] == 'a' && chdr[2] == 'c' && chdr[3] == 't' &&
                       csize >= 4u && pos + 12ull <= entry->size &&
                       spos + 12u <= (uint32_t)sizeof(synth)) {
                for (uint32_t i = 0u; i < 4u; i++) synth[spos + i] = chdr[i];
                synth[spos + 4u] = 4u;
                synth[spos + 5u] = 0u;
                synth[spos + 6u] = 0u;
                synth[spos + 7u] = 0u;
                if (exfat_read_file(vol, entry, pos + 8ull, synth + spos + 8u, 4u, &cg) == 0 &&
                    cg == 4u) {
                    spos += 12u;
                }
            }
            uint64_t step = 8ull + (uint64_t)csize + ((uint64_t)csize & 1ull);
            if (step <= 8ull && csize > 0u) break;
            pos += step;
        }
        if (have_fmt && have_data && wav_parse_stream(synth, spos, &wi) == 0) {
            set_metadata(dst, wi.duration_ms, wi.channels, 1);
            return;
        }
    }

    /* Fall through to ISO-BMFF (.m4a/.m4b) and MPEG (.mp3, including RIFF-wrapped MP3) */
    media_reader_t reader = { vol, entry };
    m4a_stream_info_t m4i;
    if (m4a_probe_stream(read_at, &reader, entry->size,
                         hdr, (uint32_t)sizeof(hdr), &m4i) == 0) {
        set_metadata(dst, m4i.duration_ms, m4i.channels, 1);
        return;
    }
    mp3_stream_info_t mi;
    if (mp3_probe_stream(read_at, &reader, entry->size,
                         hdr, (uint32_t)sizeof(hdr), &mi) == 0) {
        set_metadata(dst, mi.duration_ms, mi.channels, mi.duration_exact);
    }
}

static int media_probe_m4a_playable(media_reader_t *reader, uint64_t size, uint8_t *hdr, uint32_t cap)
{
    m4a_stream_info_t m4i;
    return (m4a_probe_stream(read_at, reader, size, hdr, cap, &m4i) == 0 &&
            m4i.total_samples > 0u) ? 1 : 0;
}

static int media_probe_mp3_playable(media_reader_t *reader, uint64_t size, uint8_t *hdr, uint32_t cap)
{
    mp3_stream_info_t mi;
    return (mp3_probe_stream(read_at, reader, size, hdr, cap, &mi) == 0 &&
            mi.total_samples > 0u && mi.audio_bytes > 0u) ? 1 : 0;
}

/* Returns 1/0 when the stream is a recognized PCM/IMA-ADPCM WAV (*out_matched = 1),
 * or 0 with *out_matched = 0 when the RIFF stream is not a supported WAV (e.g. RIFF-wrapped MP3). */
static int media_try_wav_playable(const exfat_vol_t *vol, const exfat_entry_t *entry,
                                  uint8_t *hdr, uint32_t got, int *out_matched)
{
    *out_matched = 0;
    wav_stream_info_t wi;
    if (wav_parse_stream(hdr, got, &wi) == 0) {
        *out_matched = 1;
        uint32_t min_bytes = (wi.format_tag == WAV_FMT_IMA_ADPCM)
                           ? ((uint32_t)wi.channels * 4u)
                           : (uint32_t)wi.block_align;
        if (wi.total_samples == 0u || wi.data_bytes == 0u || wi.block_align == 0u ||
            wi.block_align > 4096u || wi.data_bytes < min_bytes ||
            entry->size <= (uint64_t)wi.data_offset ||
            (entry->size - (uint64_t)wi.data_offset) < (uint64_t)min_bytes) {
            return 0;
        }
        if (wi.format_tag == WAV_FMT_IMA_ADPCM) {
            uint32_t hdr_b = (uint32_t)wi.channels * 4u;
            uint32_t blk_frames = 1u + ((uint32_t)(wi.block_align - hdr_b) * 2u) / (uint32_t)wi.channels;
            if (blk_frames > (4096u / (uint32_t)wi.channels)) {
                return 0;
            }
            uint64_t avail = entry->size - (uint64_t)wi.data_offset;
            uint32_t eff   = ((uint64_t)wi.data_bytes > avail) ? (uint32_t)avail : wi.data_bytes;
            if (eff < (uint32_t)wi.block_align && wi.channels == 2u && ((eff - hdr_b) & 7u) != 0u) {
                return 0;
            }
        }
        return 1;
    }
    if (entry->size <= 512u) {
        return 0;
    }

    /* Header extends past 512 B (e.g. LIST/JUNK/bext): walk RIFF chunks up to 4096 B using hdr[512] */
    uint32_t scan_limit = (entry->size > 4096u) ? 4096u : (uint32_t)entry->size;
    uint32_t win_off    = 0u;
    uint32_t win_len    = got;
    int      have_fmt   = 0;
    int      have_fact  = 0;
    uint32_t fact_samp  = 0u;
    uint16_t fmt_tag    = 0u;
    uint16_t channels   = 0u;
    uint16_t ba         = 0u;
    uint16_t spb        = 0u;
    uint32_t pos        = 12u;

    while (pos <= scan_limit - 8u) {
        if (pos < win_off || (pos + 8u) > (win_off + win_len)) {
            uint32_t rlen = scan_limit - pos;
            if (rlen > 512u) rlen = 512u;
            if (exfat_read_file(vol, entry, pos, hdr, rlen, &got) != 0 || got < 8u) {
                return 0;
            }
            win_off = pos;
            win_len = got;
        }
        const uint8_t *ch = &hdr[pos - win_off];
        uint32_t csize = (uint32_t)ch[4] | ((uint32_t)ch[5] << 8) |
                         ((uint32_t)ch[6] << 16) | ((uint32_t)ch[7] << 24);
        uint32_t payload = pos + 8u;

        if (ch[0] == 'f' && ch[1] == 'm' && ch[2] == 't' && ch[3] == ' ') {
            if (csize < 16u || csize > (scan_limit - payload)) {
                return 0;
            }
            uint32_t fmt_need = (csize > 20u) ? 20u : csize;
            if (payload < win_off || (payload + fmt_need) > (win_off + win_len)) {
                uint32_t rlen = scan_limit - payload;
                if (rlen > 512u) rlen = 512u;
                if (exfat_read_file(vol, entry, payload, hdr, rlen, &got) != 0 || got < fmt_need) {
                    return 0;
                }
                win_off = payload;
                win_len = got;
            }
            const uint8_t *fp = &hdr[payload - win_off];
            fmt_tag     = (uint16_t)fp[0] | ((uint16_t)fp[1] << 8);
            channels    = (uint16_t)fp[2] | ((uint16_t)fp[3] << 8);
            uint32_t sr = (uint32_t)fp[4] | ((uint32_t)fp[5] << 8) |
                          ((uint32_t)fp[6] << 16) | ((uint32_t)fp[7] << 24);
            ba          = (uint16_t)fp[12] | ((uint16_t)fp[13] << 8);
            uint16_t bits = (uint16_t)fp[14] | ((uint16_t)fp[15] << 8);
            if (fmt_tag != WAV_FMT_PCM && fmt_tag != WAV_FMT_IMA_ADPCM) {
                return 0;
            }
            *out_matched = 1;
            if ((channels != 1u && channels != 2u) || sr < 8000u || sr > 192000u ||
                ba == 0u || ba > 4096u) {
                return 0;
            }
            if (fmt_tag == WAV_FMT_PCM) {
                if (bits != 16u || ba != (uint16_t)(channels * 2u)) return 0;
                spb = 1u;
            } else {
                uint32_t hdr_b = (uint32_t)channels * 4u;
                if (bits != 4u || ba < hdr_b) return 0;
                if (channels == 2u && ((ba - hdr_b) & 7u) != 0u) return 0;
                uint32_t calc_spb = ((uint32_t)(ba - hdr_b) * 2u) / (uint32_t)channels + 1u;
                if (calc_spb == 0u || calc_spb > (4096u / (uint32_t)channels)) return 0;
                spb = (uint16_t)calc_spb;
                if (csize >= 20u) {
                    uint16_t cb_size = (uint16_t)fp[16] | ((uint16_t)fp[17] << 8);
                    if (cb_size >= 2u) {
                        uint16_t hdr_spb = (uint16_t)fp[18] | ((uint16_t)fp[19] << 8);
                        if (hdr_spb > 0u && hdr_spb != spb) return 0;
                    }
                }
            }
            have_fmt = 1;
        } else if (ch[0] == 'f' && ch[1] == 'a' && ch[2] == 'c' && ch[3] == 't') {
            if (csize >= 4u && (scan_limit - payload) >= 4u) {
                if (payload < win_off || (payload + 4u) > (win_off + win_len)) {
                    uint32_t rlen = scan_limit - payload;
                    if (rlen > 512u) rlen = 512u;
                    if (exfat_read_file(vol, entry, payload, hdr, rlen, &got) != 0 || got < 4u) {
                        return 0;
                    }
                    win_off = payload;
                    win_len = got;
                }
                const uint8_t *fp = &hdr[payload - win_off];
                fact_samp = (uint32_t)fp[0] | ((uint32_t)fp[1] << 8) |
                            ((uint32_t)fp[2] << 16) | ((uint32_t)fp[3] << 24);
                have_fact = 1;
            }
        } else if (ch[0] == 'd' && ch[1] == 'a' && ch[2] == 't' && ch[3] == 'a') {
            if (!have_fmt) {
                return 0;
            }
            *out_matched = 1;
            uint32_t min_bytes = (fmt_tag == WAV_FMT_IMA_ADPCM)
                               ? ((uint32_t)channels * 4u)
                               : (uint32_t)ba;
            if (csize < min_bytes || entry->size <= (uint64_t)payload) {
                return 0;
            }
            uint64_t avail = entry->size - (uint64_t)payload;
            if (avail < (uint64_t)min_bytes) {
                return 0;
            }
            uint32_t eff = (csize > avail) ? (uint32_t)((avail > 0xFFFFFFFFull) ? 0xFFFFFFFFu : avail) : csize;
            uint64_t samp;
            if (fmt_tag == WAV_FMT_PCM) {
                samp = (uint64_t)(eff / ba);
            } else {
                if (eff < (uint32_t)ba && channels == 2u && ((eff - (uint32_t)channels * 4u) & 7u) != 0u) {
                    return 0;
                }
                uint32_t rem   = eff % ba;
                uint32_t hdr_b = (uint32_t)channels * 4u;
                uint32_t tail  = (rem >= hdr_b)
                               ? (((rem - hdr_b) * 2u) / (uint32_t)channels + 1u)
                               : 0u;
                samp = (uint64_t)(eff / ba) * (uint64_t)spb + (uint64_t)tail;
            }
            if (have_fact && fact_samp > 0u && fact_samp < samp) {
                samp = fact_samp;
            }
            return (samp > 0u) ? 1 : 0;
        }

        uint32_t step = csize + (csize & 1u);
        if (step < csize || step > (scan_limit - payload)) {
            break;
        }
        pos = payload + step;
    }
    return 0;
}

int media_entry_is_playable(const exfat_vol_t *vol, const exfat_entry_t *entry, const char *filename)
{
    if (entry->is_dir || entry->size < 24u) return 0;
    media_reader_t reader = { vol, entry };
    uint8_t  hdr[512];
    uint32_t want = (entry->size > sizeof(hdr)) ? (uint32_t)sizeof(hdr) : (uint32_t)entry->size;
    uint32_t got  = 0u;
    if (exfat_read_file(vol, entry, 0u, hdr, want, &got) != 0 || got < 24u) {
        return 0;
    }

    if (got >= 44u && is_wave(hdr)) {
        int wav_matched = 0;
        int wav_ok      = media_try_wav_playable(vol, entry, hdr, got, &wav_matched);
        if (wav_matched) {
            return wav_ok;
        }
    }

    if (openfw_browse_ends_with_ci(filename, ".mp3")) {
        if (media_probe_mp3_playable(&reader, entry->size, hdr, (uint32_t)sizeof(hdr))) {
            return 1;
        }
        return media_probe_m4a_playable(&reader, entry->size, hdr, (uint32_t)sizeof(hdr));
    }

    if (media_probe_m4a_playable(&reader, entry->size, hdr, (uint32_t)sizeof(hdr))) {
        return 1;
    }
    return media_probe_mp3_playable(&reader, entry->size, hdr, (uint32_t)sizeof(hdr));
}
