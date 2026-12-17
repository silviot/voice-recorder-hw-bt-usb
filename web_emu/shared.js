/* Zirmeto browser emulator · Shared memory layout for app.js and worker.js.
 * SPDX-License-Identifier: MIT */
"use strict";

// SharedArrayBuffer Int32 control indices
const CTRL_WAKE_SEQ    = 0;
const CTRL_KEY_MASK    = 1;
const CTRL_REC_SW      = 2;
const CTRL_HP_PLUG     = 3;
const CTRL_VBUS        = 4;
const CTRL_VBAT_MV     = 5;
const CTRL_PWR_DOWN    = 6;
const CTRL_PWR_SEQ     = 7;
const CTRL_AUDIO_SRC   = 8;  // 0 = synthetic voice/melody, 1 = live browser mic
const CTRL_CMD         = 9;  // 1 = list SD, 3 = reboot, 4 = reset card
const CTRL_POWERED_OFF = 10;
const CTRL_BACKLIGHT   = 11;
const CTRL_SPEAKER_PA  = 12;
const CTRL_FB_VER      = 13;
const CTRL_MIC_WR      = 14;
const CTRL_MIC_RD      = 15;
const CTRL_DAC_WR      = 16;
const CTRL_DAC_RD      = 17;
const CTRL_DAC_RATE    = 18;
const CTRL_FILE_BYTES  = 19;
const CTRL_REPLACE     = 20; // 0 pending, 1 replace, -1 skip

const FB_OFFSET_BYTES  = 256;
const FB_PIXELS        = 160 * 80;
const MIC_OFFSET_BYTES = FB_OFFSET_BYTES + FB_PIXELS * 2;
const MIC_RING_SAMPLES = 32768; // ~2 s @ 16 kHz mono (Int16)
const MIC_RING_MASK    = MIC_RING_SAMPLES - 1;
const DAC_OFFSET_BYTES = MIC_OFFSET_BYTES + MIC_RING_SAMPLES * 2;
const DAC_RING_FRAMES  = 32768; // ~2 s @ 16 kHz stereo (Int16 pairs)
const DAC_RING_MASK    = DAC_RING_FRAMES - 1;

// wasm_boot runs synchronously. A message to the worker cannot be dispatched
// until it exits. Use the same wake protocol as the controls for SD requests.
// First send a UTF-8 header, then one chunk per acknowledgement for imports.
const FILE_OFFSET_BYTES = DAC_OFFSET_BYTES + DAC_RING_FRAMES * 4;
const FILE_CHUNK_BYTES = 256 * 1024;
const MAX_IMPORT_BYTES = 28 * 1024 * 1024;
const SAB_TOTAL_BYTES = FILE_OFFSET_BYTES + FILE_CHUNK_BYTES;
