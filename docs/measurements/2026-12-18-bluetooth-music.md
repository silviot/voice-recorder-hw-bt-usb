# Bluetooth music gaps after a controller stall

Field investigation, 18 December 2026

The recorder saw a long delay in Bluetooth completions. A second problem
appeared when the link recovered. The transmitter could drain decoded music
faster than the player could refill it, inserting silence into the stream.

## Recorder evidence

The retained log shows Bluetooth alone (`rt=2`), 48 kHz joint stereo,
seven SBC frames per packet, a 659-byte media MTU and a 20 ms tick.
The last selected file was 44.1 kHz stereo AAC-LC with a CWX transcript.
One packet covers 896 output frames, about 18.67 ms.

| Uptime at sample | Packets | Padded frames | Max controller turnaround | Longest completion gap so far | Time all credits occupied |
|---|---:|---:|---:|---:|---:|
| 684 s | 536 | 0 | 235 ms | 360 ms | 978 ms |
| 694 s | 478 | 6,597 | 470 ms | 398 ms | 3,628 ms |
| 702 s, pause | 219 | 8,936 | 3,203 ms | 2,219 ms | 3,909 ms |

The first two rows cover ten seconds each. Pause ends a partial interval.
The pacer reported no late ticks, refused sends or lost SBC frames here.
All three samples show bitpool 24. The 6,597 padded frames at 694 s total
137 ms of encoder input. The original `pad_pcm` includes partial packets
and idle silence, including at a pause. The counters cannot establish the
duration of an audible interruption or the cause of the controller delay.

## Operating envelope for the first scheduler revision

These are regression targets from a virtual clock. Headset buffering,
actual card latency and radio conditions still need checking on hardware.
At 44.1 kHz each stereo PCM bank holds 4,096 frames (92.9 ms). Two banks
hold 185.8 ms. Four full 1,024-frame DAC slots hold 92.9 ms. The shared
path feeds smaller slots and sometimes deliberately delays the jack for
alignment. The test transport can hold six downstream packets and four
more in the transmit queue. That represents 186.7 ms at the field packet
size. Queue capacity alone cannot establish how long a headset will play
without receiving another packet.

| Route at 44.1 kHz stereo | Tested stress | Acceptance target | Observed |
|---|---|---|---|
| Wired | Two 60 ms stops in PCM production | No empty DAC, skipped or repeated frames | Passed |
| Bluetooth, one or two banks | 19 ms per 1,024 frames, three 470 ms completion holds with 1.5 s clear between them | No padding or clipped credit, normal cadence within 1.5 s of release, peak lag ≤490 ms | 1,240 ms to recover, 459 ms peak lag |
| Bluetooth, two banks | Same decoder, one 144 ms refill after each hold, 3.2 s clear between holds | Same limits with 2 s to recover | 1,910 ms to recover, 461 ms peak lag |
| Bluetooth and jack, one bank | Two 250 ms holds, 30 ms producer stops before and during recovery | No empty DAC, sample discontinuity, BT padding or clipped credit | Passed |
| Bluetooth and jack, two banks | Two 320 ms holds, same producer stops | Same limits | Passed |

The shared-output cases feed a stereo ramp whenever CPU0 is available.
The Bluetooth-only cases model the decode time separately. Recovery time
ends when the sender clears the backlog of whole packets. Peak lag compares
packet completion against an uninterrupted delivery clock. Both matter.
After three 2,219 ms holds the sender regained cadence within 1,322 ms
of each release, yet delivery lag accumulated to 5,687 ms and the sender
counted 525 missed packet deadlines. At 48 kHz, 21 ms per 1,024 frames
and 12 SBC frames per packet, even the three 470 ms holds left debt at
the end of the run. Both conditions fall outside the targets.

Keep the source samples in order when deadlines are missed. Favor timely
delivery over fidelity during congestion and let the outputs diverge
temporarily when independent WAV reads are available. For shared music,
accept a wired pause once the queues run out of room. The playhead follows
submitted frames minus the largest outstanding source-frame count among
active outputs. This keeps the earlier listener's position on pause.

## Changes and checks

* After a stall, three packets per 20 ms can consume audio at 2.8×.
  The pacer now checks the decoded reserve before sending extra packets.
  A short first block after AAC trimming or a seek can wait up to two
  ticks for more PCM. A partial packet during playback can wait one
  tick for the decoder to finish a block. Explicit EOF lets the final
  samples drain immediately. A seek clears debt from the previous audio.
  CPU0 reports the latest block's read and decode time. The pacer bounds
  the estimate to 64–144 ms and limits the reserve by ring capacity.
* During sustained congestion the music bitpool can fall from 24 to 18
  for two seconds of audio, then step back through 24 to the negotiated
  maximum. With this packet size a 21 kB/s link cannot sustain 24.
  The lower rate trades audio fidelity for timely delivery.
* Live bookmark writes wait for buffered audio for up to one second.
  Pause, EOF, track changes and shutdown keep their immediate saves.
  Lyrics and the MP3 index request 32 ms on the DAC and 64 ms on BT.
  A live save requests 64 ms on the DAC (up to three producer slots)
  and 128 ms on BT, relaxed to 80 ms after 500 ms. Each route checks
  only its active queues. Lockstep caps the DAC request at 896 frames
  so a small alignment queue can still make progress on storage.
  CPU0 batches adjacent lyric sectors and yields between word-cache
  fills. Cached highlighting continues when the audio reserve is low.
  Forward jumps in an unindexed transcript continue from the current
  window without rereading the file from the beginning.

| Host test | Before | After |
|---|---:|---:|
| Three 470 ms completion holds, two banks, 19 ms per 1,024-frame decode | 8,875 padded frames | 0 |
| 16 seconds at 21 kB/s, peak packet arrival lag | 2,001 ms | 237 ms |
| Cold lyric seek at 500 s, indexed, 30 ms per read | 12 consecutive reads | 2 reads with an audio refill between |
| Full track, steady delivery, padding between real samples | 4,240 frames | 0 |
| Full track, repeated completion holds, padding between real samples | 72,548 frames | 0 |

The full-track test used the firmware player, resampler, pacer and SBC
encoder with a simulated transport. It charged 16 ms per AAC block, 15 ms
per lyric read and 40 ms for the first bookmark. The stress run withheld
completions for 197, 358, 399, 470 and 2,219 ms every 20 seconds. These
synthetic holds deliberately repeat delays inspired by log peaks. The
log lacks the timing needed for a packet-by-packet replay.

All 12,145,875 source frames were consumed. The SHA-256 of the unpadded
stereo PCM entering the encoder matched across the before and after runs.
The 275.4-second track still took 301.9 seconds on the stressed virtual
clock. An extended loss of radio service can outlast the headset buffer.
Only a listening test on hardware can establish what the listener hears.

Additional host tests covered three timing risks.

* A 144 ms decoder refill fell at 93 offsets in the 1.2 seconds after a
  470 ms hold. With two decoder speeds (16 and 19 ms per block) and two
  tick schedules (regular and jittered), all 372 runs finished without
  padding or credit clipping.
* Starting at 12 positions in the track, including its final second,
  produced no padding between music samples in 192 combinations of
  ring size, tick offset and simulated read and decode costs.
* In 48 pause and resume trials the simulated headset session restarted
  after each 470 or 2,219 ms hold and stayed open in the steady control.
  The new `live_pad` counter excluded the intentional pauses.

## Simultaneous wired and Bluetooth output

The field log shows Bluetooth alone. In a separate test the wired jack
shared a 44.1 kHz stereo ring with the headset, with six packets allowed
downstream and four in the transmit queue. Three 470 ms holds separated
by 1.5 seconds exhausted the DAC queue for 251 ms in total. The Bluetooth
encoder still had no padding. A shared ring cannot keep feeding the jack
indefinitely while retaining every sample for a blocked headset. The
independent WAV jack reader does not use this path.

## High-rate sources

The packet-size sweep exposed a separate failure on a healthy link.
At 192 kHz stereo a 12-frame SBC packet at 48 kHz needs 6,144 source
frames, more than the 4,096 frames in one bank. BTC can encode the
entire packet before CPU0 can write again. Even a seven-frame packet
can exhaust the ring when two packets fall due on a 20 ms tick.

With one bank and this MTU the sender now uses seven frames and a 15 ms
tick. In a four-second run with 1 ms per refill this cut padding from
38,401 connection frames to zero and ended within one packet of the
expected time. Two banks can keep the original 12 frames and 20 ms tick.
An active stream that needs resizing uses one local SUSPEND/START.

The host sweep combined 44.1, 48, 88.2, 96, 176.4 and 192 kHz stereo,
both connection rates, one and two banks, packet limits of 5–15 SBC
frames and 1 or 3 ms per 1,024-frame refill. It ran each case with a
healthy link and with two 470 ms completion holds. The original sender
padded 66 of 528 healthy runs. The revised sender padded none of the
1,056 runs. Some stressed cases still clipped timing credit. These
tests establish packet capacity and cadence with a fast source. They
cannot establish SD throughput on the recorder at 192 kHz.

## Regression checks

`make -C open_fw BT=1 LOGS=1 test-bt-hp` exercises the pacer, rate changes,
decoded SBC frame counts, pause accounting and slow AAC bookmark writes.
`make -C open_fw BT=1 LOGS=1 test-bt-host` includes the headset session
test S7b. It checks that changing to a 192 kHz track rearms the timer
once and keeps the connection open.
`make -C open_fw BT=1 LOGS=1 test-host-san` checks indexed and unindexed
lyric reads, paused seeks and the bookmark deadline across timer wrap.
The full-track comparison used private media outside the automated suite.

The automated tests retain 12 trace fingerprints from immediately before
the pacing extraction. All 4,494 ticks matched after extraction under
both GCC and Clang. To inspect the individual rows, use the following
command.

```sh
OPENFW_TRACE_PLAYBACK=1 make -C open_fw BT=1 LOGS=1 test-bt-hp | grep '^TRACE '
```

In order, each row records elapsed milliseconds, packets sent, RTP
timestamp, queued source frames, transmit and downstream packet counts,
padded connection frames, back-pressure state, clipped packet count,
bitpool, queued DAC frames and played DAC frames. Check the timing and
continuity assertions before accepting any change in the fingerprints.

## Recorder verification still needed

Use a diagnostic build (`LOGS=1`) with the original headset and a 44.1 kHz
AAC track with lyrics. Record the observed packet size, ring bank count and
route. Listen through startup, a seek and the first minute of continuous
play. Note the playhead time of any defect before pausing and resuming.
Repeat with the jack attached. Capture the 4 KiB log promptly after each
run so later samples cannot overwrite the relevant interval.

Compare `acl`, `nocp`, `full` and `cl` with `live_pad`. The latter counts
padding between successful writes in one playback epoch and appears
when it or `pad_pcm` changes. A gap is confirmed on the next refill,
which can fall in the next reporting interval. Check `dry` and `rs`
separately for a wired underrun or skipped tap frames. A gap heard with
zero `live_pad` can still be caused by late delivery to the headset.
