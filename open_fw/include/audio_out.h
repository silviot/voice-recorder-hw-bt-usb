/* Audio output sink API (docs/BT_A2DP_DESIGN.md §3.1). The player talks to "the output", not to the DAC, so the same
 * code can feed the DAC, a Bluetooth headset (A2DP source) or both.
 *
 * BT=0 (default image): macros only, aliasing the audio_dac_* calls one to one, so the default image is unchanged
 * (the gate is a byte compare of the image, not this comment). BT=1: src/audio_out.c dispatches per file between
 * the DAC sink, the A2DP sink (bt_port/hp_sink.c + hp_tx.c) and both at once.
 * SPDX-License-Identifier: MIT */
#ifndef AUDIO_OUT_H
#define AUDIO_OUT_H
#include <stdint.h>
#include "openfw.h"

#if defined(OPENFW_BT_BLUEDROID) && OPENFW_BT_BLUEDROID

/* Output mode setting: applied at the next aout_start(); the player also restarts the output mid-file (at the heard
 * position) when the headset comes or goes (docs/BT_A2DP_HP_SESSION.md "Output follows the headset"). */
typedef enum {
    AOUT_MODE_SPEAKER = 0,   /* DAC: speaker or wired headphones, as today */
    AOUT_MODE_HEADPHONES,    /* Bluetooth headset, plus the wired jack whenever one is plugged (aout_set_jack: route
                              * BOTH, or the jack alone once the headset is gone); the speaker only as the fallback a
                              * play press allowed (aout_set_fallback_ok): never by itself */
    AOUT_MODE_BOTH,          /* DAC and headset together; the DAC is delayed by the headset's latency estimate */
} aout_mode_t;

/* Route of the current file. */
typedef enum { AOUT_ROUTE_NONE = 0, AOUT_ROUTE_DAC, AOUT_ROUTE_BT, AOUT_ROUTE_BOTH } aout_route_t;

int      aout_start(uint32_t src_rate, uint8_t vol_0_31);       /* 0 = ok; never blocks on the headset (async START) */
int      aout_write(const int16_t *pcm, uint32_t n, uint8_t ch);/* frames accepted, 0 = full (partial ok) */
void     aout_report_refill(uint32_t elapsed_ms);               /* one source block, excluding output waits */
int      aout_is_busy(void);                                    /* real (non-pad) audio still to be heard */
int      aout_drain_busy(void);                                 /* signal end of input, then report pending audio */
void     aout_flush(void);                                      /* drop everything not yet heard (best effort) */
uint32_t aout_queued_frames(void);                              /* source-rate frames written but not yet heard */
/* Can the app spend a short interval on background I/O? Check each active PCM
 * queue, not downstream Bluetooth latency or frames saved for rewind. */
int      aout_has_read_slack(uint32_t dac_frames, uint32_t bt_frames);
void     aout_set_mute(int muted);
void     aout_set_volume(uint8_t vol_0_31, uint16_t dig_0_511);
/* BT=1: the DAC at dac_vol, the headset's PCM gain at bt_vol (31 = unity while the headset does absolute volume:
 * its own volume then sets the level; output mode BOTH must not take the speaker / jack to 31 with it). */
void     aout_set_volume_split(uint8_t dac_vol_0_31, uint8_t bt_vol_0_31, uint16_t dig_0_511);
void     aout_stop(void);                                       /* end of this file, not end of the BT session */
/* Between music files. Drop queued audio as on stop, but allow a same-rate
 * BOTH route to reuse the muted DAC. End the playlist with aout_stop() even
 * if selecting or opening the next file failed. */
void     aout_next_track(void);
int      aout_is_bt(void);                                      /* the current file goes to a headset */

void         aout_set_mode(aout_mode_t mode);
aout_mode_t  aout_get_mode(void);
aout_route_t aout_route(void);
/* Channel count of the next file's ring (1 keeps mono sources mono up to the encoder); default 2. */
void         aout_set_src_channels(uint8_t ch);
/* Privacy rule: audio never moves from the headset to the loudspeaker by itself. With mode HEADPHONES and no usable
 * headset stream, aout_start() takes the DAC only while this permission is set; a user's play press sets it (main.c
 * hp_auto_connect_for_play, the player's play key). Any start that reaches the headset clears it, so once audio was
 * on the headset only a new play press can bring it to the speaker. */
void         aout_set_fallback_ok(int ok);
int          aout_fallback_ok(void);
/* The current file plays on the DAC alone although the mode wants the headset (HEADPHONES fallback, BOTH without a
 * headset): the player moves it to the headset when the stream becomes ready. */
int          aout_bt_missing(void);

/* ---- the wired jack in mode HEADPHONES (user request 2026-12-02; docs/BT_A2DP_DESIGN.md §3.1 R-14) ----
 * A plugged jack is an output of its own: a file on the headset also plays on the jack (route BOTH, the ring's tap
 * feeding the DAC as in mode BOTH, same volume policy), and the jack alone keeps the file going when the headset goes.
 * The speaker is never part of it: the privacy rule above is about the loudspeaker. The player reports the debounced
 * jack state; other modes only store it. */
void         aout_set_jack(int plugged);   /* stored for aout_start() / aout_jack_follow(); never changes the route */
/* Mode HEADPHONES, a file on the headset: bring the route in line with the stored jack state WITHOUT restarting the
 * headset stream (no START / SUSPEND, no flush of the ring): BT + jack -> BOTH (the DAC started at dac_vol, the tap
 * begins at the newest ring frame, so pump_dac holds the jack back until the headset reaches that frame); BOTH + no
 * jack -> BT (the DAC stopped, the tap off; the headset reader is untouched). The DAC start busy-waits ~50 ms, so a
 * plug waits for a refilled ring unless the file is muted (paused) or force is set (the player waited long enough).
 * 1 = the route changed, 0 = nothing to do now (other modes / routes, the ring not yet refilled), -1 = the jack
 * cannot be added (ring in the DAC buffer, a rate the DAC refuses). */
int          aout_jack_follow(uint8_t dac_vol, int force);
/* Mode HEADPHONES, the current file plays on the DAC for the jack alone (no headset stream, no play press behind it):
 * it must stop when the jack goes (the player pauses), and the speaker amp never comes on for it. */
int          aout_jack_only(void);
/* 1x WAV, jack + headset. Call before each normal refill pass, even
 * while the headset ring is full or draining. After initial alignment the
 * DAC runs on its own clock. Use the ring when possible, otherwise read
 * from the file at the jack's position. read_lr runs synchronously here
 * only, on CPU0. Both it and the pump return zero on success. */
typedef int (*aout_read_lr_t)(void *ctx, uint32_t frame, uint32_t frames, int16_t *lr);
int          aout_wav_refill(uint32_t submitted, uint32_t total, int16_t *slot_lr,
                             aout_read_lr_t read_lr, void *ctx);
int          aout_wav_running(void);
uint32_t     aout_wav_lead_ms(void); /* estimated wired lead over BT, whole DMA slots and reported/default latency */
/* Sample before a user pause mutes and flushes the evidence. Healthy
 * streams can stay open for instant resume. */
int          aout_pause_needs_restart(void);
/* A dropped link leaves the jack playing. Resume ordinary DAC writes
 * exactly after the last DMA slot, without flushing it. */
int          aout_keep_wired(uint32_t *next_frame);
/* The speaker amp may come on for the current route: never on the headset alone; in mode HEADPHONES only on the
 * fallback a play press allowed, never for the jack's DAC (route BOTH, aout_jack_only) or with no route. Modes SPEAKER
 * and BOTH: every route but the headset alone, as before. */
int          aout_spk_ok(void);

/* ---- headset binding (the BT headphones session, bt_hp, milestone H5) ---- */
typedef struct {
    int  (*stream_ready)(void);    /* A2DP stream OPEN, STARTED or SUSPENDED */
    /* Want the stream STARTED: called by aout_start, every accepted write and unmute (demand start, rev 3 R-5).
     * Must be cheap and idempotent: bt_hp ignores it while STARTED or with a START outstanding. Never blocks. */
    void (*request_start)(void);
} aout_bt_link_t;
/* tx/sink: the session's transmit path and PCM ring (bt_port/hp_tx.h, hp_sink.h), sink already initialised with
 * its storage. ring_is_dac_buf: the ring borrows the DAC's slot buffer (audio_dac_borrow_buf), so BOTH cannot run
 * and degrades to the headset only. NULL link detaches. */
void aout_bt_attach(void *tx, void *sink, const aout_bt_link_t *link, int ring_is_dac_buf);

typedef struct {
    uint32_t both_degraded, start_no_bt, ch_expand, dac_pump_frames, dac_pump_calls;
    uint32_t dac_resync_frames;   /* BOTH: tap frames dropped after the DAC ran dry (pump_dac) */
    uint32_t fallback_starts;     /* HEADPHONES: starts on the DAC that a play press allowed (no headset stream) */
    uint32_t jack_adds, jack_drops;   /* HEADPHONES: the jack joined / left a headset file in place (aout_jack_follow) */
    uint32_t jack_starts;         /* HEADPHONES: starts on the DAC for the jack alone (no headset stream, no press) */
    /* BOTH, field diagnostics (main.c "HH" line): the DAC found empty by pump_dac while unmuted (a gap on the jack),
     * lockstep <-> early switches, and the last pass's tap position (frames the DAC trails the headset by, frames
     * the tap holds behind the headset's reader) */
    uint32_t last_dry_poll_us, last_dry_trail, last_dry_target;
    uint32_t dac_dry, early_flips, last_behind, last_trail;
    uint32_t wired_read_frames;  /* jack PCM supplied independently of the headset ring */
    uint32_t live_pad_pcm;       /* BT padding between accepted writes in the same playback epoch */
    uint8_t  last_early;
} aout_stats_t;
void aout_get_stats(aout_stats_t *out);

/* audio_dac.c (BT=1 only): lend the 16 KiB DAC slot buffer while the DAC is stopped (NULL while it runs). */
int16_t *audio_dac_borrow_buf(uint32_t *out_bytes);

#else /* BT=0: the DAC, one to one */

#define aout_start(rate, vol)     audio_dac_start((rate), (vol))
#define aout_write(pcm, n, ch)    audio_dac_write_stereo((pcm), (n))
#define aout_is_busy()            audio_dac_is_busy()
#define aout_drain_busy()         audio_dac_is_busy()
#define aout_flush()              audio_dac_flush()
#define aout_queued_frames()      audio_dac_queued_frames()
#define aout_has_read_slack(d, b) (audio_dac_queued_frames() >= (d))
#define aout_set_mute(m)          audio_dac_set_mute(m)
#define aout_set_volume(v, d)     audio_dac_set_volume((v), (d))
#define aout_stop()               audio_dac_stop()
#define aout_is_bt()              0

#endif
#endif
