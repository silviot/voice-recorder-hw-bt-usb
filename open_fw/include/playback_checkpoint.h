/* CPU0 policy for persisting the live playhead. No filesystem or UI dependency.
 * SPDX-License-Identifier: MIT
 */
#ifndef OPENFW_PLAYBACK_CHECKPOINT_H
#define OPENFW_PLAYBACK_CHECKPOINT_H

#include <stdint.h>

typedef struct {
    uint32_t now_ms;
    uint32_t pos_sec;
    uint16_t batt_mv;       /* zero means not measured */
    uint8_t state;          /* player model: 0 playing, 1 paused, 2 ended */
    int8_t scrub_speed;     /* zero at normal playback speed */
    uint8_t calibrated;     /* false while the decoder only has a coarse seek estimate */
    uint8_t recording;
} playback_progress_t;

typedef struct {
    uint32_t last_attempt_ms;
    uint32_t saved_pos;
    uint8_t paused;
    uint8_t was_scrubbing;
    uint8_t seek_pending;
    uint8_t eof_saved;
    uint8_t retry;
} playback_checkpoint_t;

void playback_checkpoint_start(playback_checkpoint_t *s, uint32_t now_ms, uint32_t pos_sec);
/* Sample after audio has started. When due, the caller writes the current
 * position (a done marker at EOF) and reports the result for this sample.
 * Media ownership and per-card write-failure limits remain with the caller. */
int playback_checkpoint_due(playback_checkpoint_t *s, const playback_progress_t *p);
void playback_checkpoint_result(playback_checkpoint_t *s, const playback_progress_t *p, int success);

#endif
