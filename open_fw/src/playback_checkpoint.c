/* Playback bookmark cadence shared by .autoplay.state and last_loc.bin.
 * SPDX-License-Identifier: MIT
 */
#include "playback_checkpoint.h"

#define PERIOD_MS        60000u
#define LOW_BAT_PERIOD_MS 15000u
#define LOW_BAT_MV         3500u
#define COALESCE_MS        5000u

void playback_checkpoint_start(playback_checkpoint_t *s, uint32_t now_ms, uint32_t pos_sec)
{
    *s = (playback_checkpoint_t){ .last_attempt_ms = now_ms, .saved_pos = pos_sec };
}

int playback_checkpoint_due(playback_checkpoint_t *s, const playback_progress_t *p)
{
    int ended = p->state == 2u;
    if (!ended) s->eof_saved = 0u; /* replay from the end screen */
    if (p->scrub_speed != 0) {
        s->was_scrubbing = 1u;
        return 0;
    }
    if (s->was_scrubbing) {
        s->was_scrubbing = 0u;
        s->seek_pending = 1u;
    }
    if (p->recording || (!ended && !p->calibrated)) return 0;

    int pause_edge = p->state == 1u && !s->paused;
    s->paused = p->state == 1u;
    uint32_t elapsed = p->now_ms - s->last_attempt_ms;
    if (s->retry) return elapsed >= COALESCE_MS;
    if (ended) return !s->eof_saved;
    if (s->seek_pending) return 1;
    if (p->pos_sec == s->saved_pos) return 0;
    if (s->paused) return pause_edge || elapsed >= COALESCE_MS;
    return elapsed >= ((p->batt_mv && p->batt_mv < LOW_BAT_MV) ? LOW_BAT_PERIOD_MS : PERIOD_MS);
}

void playback_checkpoint_result(playback_checkpoint_t *s, const playback_progress_t *p, int success)
{
    s->last_attempt_ms = p->now_ms;
    s->retry = !success;
    if (success) {
        s->saved_pos = (p->state == 2u) ? UINT32_MAX : p->pos_sec;
        s->seek_pending = 0u;
        s->eof_saved = p->state == 2u;
    }
}
