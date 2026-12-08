/* CPU0 only: both probes perform synchronous storage I/O. SPDX-License-Identifier: MIT */
#ifndef OPENFW_MEDIA_PROBE_H
#define OPENFW_MEDIA_PROBE_H

#include "openfw_fs.h"
#include "openfw_ui.h"

/* Sniff the content; update only duration_sec, duration_known and channels.
 * Unknown duration is not a reason to discard a saved playback position. */
void media_read_metadata(const exfat_vol_t *vol, const exfat_entry_t *entry, ui_file_entry_t *dst);

/* Validate using the format selected by filename, including available WAV payload. */
int media_entry_is_playable(const exfat_vol_t *vol, const exfat_entry_t *entry, const char *filename);

#endif
