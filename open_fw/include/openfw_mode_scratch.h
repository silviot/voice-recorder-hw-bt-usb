/*
 * Mutually-Exclusive CPU0 Mode Scratch Union
 *
 * The player codecs, USB MSC and recorder never run concurrently on the
 * CPU0 task. The MP3 workspace sets the size of the shared pool. The WAV
 * reader for a wired listener uses the spare space in its own arm.
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef OPENFW_MODE_SCRATCH_H
#define OPENFW_MODE_SCRATCH_H

#include <stdint.h>
#include "audio_dsp.h"
#include "openfw_mp3.h"
#include "openfw_m4a.h"
#include "openfw_usb_msc.h"

#define PLAYER_MP3_RECENT_CAP 32u
#define PLAYER_MP3_ANCHOR_CAP 64u

typedef struct {
    uint32_t fidx;
    uint32_t byte_off;
} player_mp3_anchor_t;

#if (defined(__arm__) && !defined(OPENFW_HOST_MMIO)) || defined(OPENFW_HOST_MODE_SCRATCH)

typedef union {
    struct {
        uint8_t file_buf[4096] __attribute__((aligned(4)));
        int16_t dec_pcm[4096]  __attribute__((aligned(4)));
        int16_t mono_tx[2048]  __attribute__((aligned(4)));
        int16_t wired_pcm[4096] __attribute__((aligned(4)));
    } player;
    struct {
        uint8_t             in_buf[2048]                    __attribute__((aligned(4)));
        int16_t             dec_pcm[2304]                   __attribute__((aligned(4)));
        int16_t             mono_tx[1152]                   __attribute__((aligned(4)));
        player_mp3_anchor_t recent[PLAYER_MP3_RECENT_CAP]   __attribute__((aligned(4)));
        player_mp3_anchor_t anchors[PLAYER_MP3_ANCHOR_CAP]  __attribute__((aligned(4)));
        mp3_dec_t           dec                             __attribute__((aligned(4)));
        mp3_scratch_t       scratch                         __attribute__((aligned(4)));
    } mp3;
    openfw_m4a_scratch_t m4a;
    struct {
        uint8_t sec_buf[USB_MSC_BUF_BYTES] __attribute__((aligned(4)));
    } msc;
    struct {
        audio_vor_t vor;
        int16_t     proc_buf[4096] __attribute__((aligned(4)));
    } rec;
} openfw_mode_scratch_t __attribute__((aligned(8)));

_Static_assert((sizeof(((openfw_mode_scratch_t *)0)->player) % 4u) == 0u,
               "player scratch must be 4-byte multiple");
_Static_assert(sizeof(((openfw_mode_scratch_t *)0)->player) <= sizeof(((openfw_mode_scratch_t *)0)->mp3),
               "WAV scratch must not grow g_openfw_mode_scratch");
_Static_assert((sizeof(((openfw_mode_scratch_t *)0)->mp3) % 4u) == 0u,
               "mp3 scratch must be 4-byte multiple");
_Static_assert((sizeof(((openfw_mode_scratch_t *)0)->m4a) % 4u) == 0u,
               "m4a scratch must be 4-byte multiple");
_Static_assert(sizeof(((openfw_mode_scratch_t *)0)->m4a) <= sizeof(((openfw_mode_scratch_t *)0)->mp3),
               "m4a scratch must not grow g_openfw_mode_scratch");
_Static_assert((sizeof(((openfw_mode_scratch_t *)0)->msc) % 4u) == 0u,
               "msc scratch must be 4-byte multiple");
_Static_assert((sizeof(((openfw_mode_scratch_t *)0)->rec) % 4u) == 0u,
               "rec scratch must be 4-byte multiple");

extern openfw_mode_scratch_t g_openfw_mode_scratch;

static inline void openfw_mode_scratch_zero(void *dst, uint32_t bytes)
{
    volatile uint8_t *p8 = (volatile uint8_t *)dst;
    for (uint32_t i = 0u; i < bytes; i++) {
        p8[i] = 0u;
    }
}

#endif /* (defined(__arm__) && !defined(OPENFW_HOST_MMIO)) || defined(OPENFW_HOST_MODE_SCRATCH) */

#endif /* OPENFW_MODE_SCRATCH_H */
