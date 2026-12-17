# CWR1 prepared transcripts

A recorder advertising `cwr=1` in XREC PONG accepts an optional rendering extension
inside the existing `REC,<stem>.cwx` upload. The first bytes through the last word
are the ordinary CWX1 file. A reader counting CWX1 words stops there. A missing or
unreadable extension leaves the native transcript available. An empty transcript
has no extension. PUTEND replaces both representations together.

## Binary layout

Numbers are unsigned little-endian. Append these sections after the last CWX1 word.

1. Variable-length row records in display order.
2. One eight-byte index entry per row. The first u32 is the first span's start
   time in milliseconds, in nondecreasing order. The second u32 is the offset
   from the beginning of the row records. The last row ends at the index.
3. A 16-byte footer containing ASCII `CWR1`, the absolute u32 byte offset of the
   first row, the u32 row count and a copy of the u32 CWX1 word count.

Each row starts with four bytes holding the zero-based CWX1 speaker index,
a turn-start flag (0 or 1), a span count (1 through 12), and zero. Each span
uses ten bytes holding start and end milliseconds (two u32 values) and the
left and exclusive right pixel boundaries (two bytes, 0 ≤ left < right ≤ 150).
Spans are in speech order. Their horizontal positions can move in either direction.
Timed tokens crossing line breaks have a separate span on each line. Zirmeto Android
interpolates their timing by UTF-16 position and preserves speaker-turn order.

The rest of the record is a 150 × 16 alpha mask. Each byte packs four pixels
from most to least significant, in row-major order without row padding.
Coverage values 0, 1, 2 and 3 mean transparent, one third, two thirds and opaque.
For each run, the control byte's low seven bits give the byte count minus one.
Bit 7 set emits that many zero bytes. Otherwise copy that many literal bytes
following the control. The result must be exactly 600 bytes. Writers should
combine consecutive transparent bytes and consecutive nonzero bytes into
maximal runs up to 128 bytes. The decoder limits a record to 1040 bytes.

## Playback

The 64-pixel viewport has four visible rows plus one above and one below.
CPU0 uses the time index for seeks and preloads at most one new mask per poll
while paused or when the output queues have read slack. The display consumes
only SRAM snapshots. Four 3600-byte pages share the existing experiment output
region during playback, one for the pager, two for the CPU1 mailbox and one
for LVGL redraws after the mailbox is released. Playing a prepared transcript
supersedes any undumped experiment output. No fonts or files are opened by LVGL.

The phone shapes the original words before CWX1 punctuation normalization and
byte truncation. Speaker labels, menus and filenames still use built-in fonts.
One rectangle per timed span approximates selections with disjoint visual runs.
Changing the display geometry requires a new advertised format version.
