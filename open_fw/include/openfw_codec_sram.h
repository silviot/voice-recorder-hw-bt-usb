/* Only CPU0's player decodes a file. The MP3 and AAC kernels can share
 * the same SRAM, just like their workspaces. Probes and the concurrent
 * Bluetooth resampler must never depend on the selected decoder.
 * SPDX-License-Identifier: MIT */
#ifndef OPENFW_CODEC_SRAM_H
#define OPENFW_CODEC_SRAM_H

typedef enum {
    OPENFW_CODEC_MP3 = 1,
    OPENFW_CODEC_AAC
} openfw_codec_t;

#if defined(__arm__) && OPENFW_BT_BLUEDROID && !OPENFW_ENABLE_USB_EXP && !defined(OPENFW_HOST_MMIO)
#define OPENFW_CODEC_SRAM 1
#define CODEC_SHARED_TABLE __attribute__((section(".codec_tables")))
void openfw_codec_select(openfw_codec_t codec);
#else
#define OPENFW_CODEC_SRAM 0
#define CODEC_SHARED_TABLE
static inline void openfw_codec_select(openfw_codec_t codec) { (void)codec; }
#endif

#endif
