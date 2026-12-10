/* SPDX-License-Identifier: MIT */
#include <assert.h>
#include <stdio.h>
#include "playback_checkpoint.h"

static void test_periodic(void)
{
    playback_checkpoint_t s;
    playback_progress_t p = { .calibrated = 1, .batt_mv = 4000 };
    playback_checkpoint_start(&s, 0, 0);
    unsigned writes = 0;
    for (p.now_ms = 0; p.now_ms <= 3600000u; p.now_ms += 120u) {
        p.pos_sec = p.now_ms / 1000u;
        if (playback_checkpoint_due(&s, &p)) {
            playback_checkpoint_result(&s, &p, 1);
            writes++;
        }
    }
    assert(writes == 60u);

    /* No change, no SD wear. A depleted battery shortens the interval, even
     * when the tick clock wraps between the previous save and this tick. */
    uint32_t start = UINT32_MAX - 1000u;
    playback_checkpoint_start(&s, start, 8);
    p.batt_mv = 3400;
    p.now_ms = start + 14999u;
    p.pos_sec = 10;
    assert(!playback_checkpoint_due(&s, &p));
    p.now_ms++;
    p.pos_sec = 8;
    assert(!playback_checkpoint_due(&s, &p));
    p.pos_sec++;
    assert(playback_checkpoint_due(&s, &p));
    p.batt_mv = 0;
    assert(!playback_checkpoint_due(&s, &p));
}

static void test_pause_write_failure(void)
{
    playback_checkpoint_t s;
    playback_checkpoint_start(&s, 1000, 12);
    playback_progress_t p = { .calibrated = 1, .state = 1, .pos_sec = 14, .now_ms = 3000 };
    assert(playback_checkpoint_due(&s, &p)); /* pause edge */
    playback_checkpoint_result(&s, &p, 0);
    p.now_ms += 4999;
    assert(!playback_checkpoint_due(&s, &p));
    p.now_ms++;
    assert(playback_checkpoint_due(&s, &p)); /* still paused at exactly the same position */
    playback_checkpoint_result(&s, &p, 1);
    assert(!playback_checkpoint_due(&s, &p));
    p.pos_sec += 10;
    p.now_ms += 4999;
    assert(!playback_checkpoint_due(&s, &p)); /* coalesce skips while paused */
    p.now_ms++;
    assert(playback_checkpoint_due(&s, &p));
}

static void test_seek_record_and_replay(void)
{
    playback_checkpoint_t s;
    playback_checkpoint_start(&s, 0, 0);
    playback_progress_t p = { .pos_sec = 90, .scrub_speed = 4, .calibrated = 1 };
    assert(!playback_checkpoint_due(&s, &p));
    p.scrub_speed = 0;
    p.calibrated = 0;
    assert(!playback_checkpoint_due(&s, &p)); /* release at an estimated position */
    p.calibrated = 1;
    p.recording = 1;
    assert(!playback_checkpoint_due(&s, &p));
    p.recording = 0;
    p.pos_sec = 87;
    assert(playback_checkpoint_due(&s, &p)); /* release was not lost */
    playback_checkpoint_result(&s, &p, 1);
    assert(!playback_checkpoint_due(&s, &p));
    p.state = 2;
    p.calibrated = 0;
    assert(playback_checkpoint_due(&s, &p)); /* EOF needs no estimated position */
    playback_checkpoint_result(&s, &p, 1);
    assert(!playback_checkpoint_due(&s, &p));
    p.state = 0;
    assert(!playback_checkpoint_due(&s, &p));
    p.state = 2;
    assert(playback_checkpoint_due(&s, &p)); /* replay can finish again */
    playback_checkpoint_result(&s, &p, 1);

    /* Replay from the end screen or from a DONE track (saved_pos == UINT32_MAX):
     * pausing at 0:00 or at pos_sec == dur_sec must still fire a checkpoint so
     * DONE is replaced by the paused position instead of aliasing saved_pos. */
    p.state = 1;
    p.calibrated = 1;
    p.now_ms += 500;
    assert(playback_checkpoint_due(&s, &p)); /* pos_sec == 87 (same as EOF pos_sec) */
    playback_checkpoint_result(&s, &p, 1);

    playback_checkpoint_start(&s, 1000, UINT32_MAX);
    p = (playback_progress_t){ .now_ms = 1200, .pos_sec = 0, .state = 1, .calibrated = 1 };
    assert(playback_checkpoint_due(&s, &p)); /* pause at 0:00 on a DONE chapter */
}

int main(void)
{
    test_periodic();
    test_pause_write_failure();
    test_seek_record_and_replay();
    puts("playback checkpoint tests passed");
    return 0;
}
