# BT headphones mode: the session, UI, bench and scenario S (implementation record)

Branch `feat/bt-a2dp`, on top of the integrated audio core (H0/H1, `docs/BT_A2DP_H0_H1.md`) and controller work (H2,
merge `08bee01`). Implements the pragmatic subset of milestones H3-H6 of `docs/BT_A2DP_DESIGN.md` (rev 3, kept on
`feat/freertos-bluedroid`) needed for a first silicon test with real headphones. **This file is the live log for this
work: fold it into the design's live log section** (the design file lives in the other worktree). Paths are relative to
`open_fw/`. The silicon recipe is in `docs/BT_HW_RESULTS.md`, "Headphones (BT=1) on silicon: how to test".

## What is in place

| Part | Files | Notes |
|---|---|---|
| Session | `bt_port/bt_hp.h`, `bt_port/bt_hp_bluedroid.c` | Design §6: states OFF/UP/CONFIG/READY/FAULTED, link NONE/CONNECTING/OPEN/STARTED/STALLED. Config per §5.4 (GAP, AVRC CT+TG with the passthrough filter, A2DP source init, SEPs after PROF_STATE). Discovery with the CoD audio filter and names; pick → pairing window (120 s, that address only) → connect; Just Works through patch 0036; AUTH check; A2DP connect; transmit path wired in BTC context; media control one-at-a-time with one START retry; demand start; idle suspend 20 s; remote SUSPEND / unasked START; reconnect backoff 0/3/10/30/60 s then every 60 s; credit stall → 0406 → reconnect, escalation after 8 s (stop + restart of headphones mode, which reconnects); AVRCP keys and absolute volume (capabilities, register, re-register after CHANGED, SetAbsoluteVolume); teardown. |
| Shared platform | `bt_port/bt_xrec_bluedroid.h` (`bt_xrec_plat_set_mode`), `bt_xrec_fw.c`, `bt_store.c` (`bt_store_reset`) | Both modes use phone mode's platform seam: bring-up/teardown jobs, the 2 s hard-stop deadline, hard path, entropy + ROM key staging, controller notes, bond store. The mode picks `bt_bonds.bin` or `bt_hp_bonds.bin`, resets the RAM store on a mode change (§6.4), and adds the profile teardown (AVRC + A2DP deinit, ≤ 600 ms) to the down job. `bt_shutdown()` stops either mode; each mode refuses to start while the other runs. |
| Settings file | `bt_xrec_fw.c` (`bt_hp_plat_cfg_*`) | `SD:/bt_hp_cfg.bin` (136 B in v2, reads 40 B v1): output mode, `bt_vol`, last headset and up to three older display names keyed by address. |
| Bluedroid patches | 0036-0039 (`third_party/bluedroid_patches/README.md`) | 0036 Just Works hook (design patch D); 0037/0038 event/message copy sizes (ASan over-reads found by scenario S); 0039 local AV close on deregister (design patch E). |
| Transmit path | `hp_tx.c` (`nocp_gap_max_ms`), `hp_tx_bd.c` (`hp_tx_bd_close_acl`) | Stats for the bench; the stall's 0406. |
| Output / player | `src/audio_out.c`, `src/player.c` | Detach while a file plays drops the headset route; player: PA off on the headset route, AVRCP keys past the screen-off gate, headset events pause with the snapshot rewind, `bt_vol` volume (gain unity with absolute volume), toasts. Since 2026-12-02 the output follows the headset (fallback on a play press, move to the headset, Both keeps the speaker): "Output follows the headset" below. Since 2026-12-03 a wired jack plays beside the headset in output `Headphones`: "The wired jack in output Headphones" below. |
| UI | `include/openfw_ui.h`, `src/ui/ui_screens.c`, `src/main.c` | `UI_SCR_LIST`: a generic list on the Settings layout. Bluetooth tile → `Phone (sync)` / `Headphones`; headphones screen; Settings row `Audio output` (Speaker/Headphones/Both) before About. English, `/* TODO(i18n) */`. BT=0 image unchanged (FIRM CRC-16 0xC786). |
| Bench | `bt_port/bt_bench.c/.h`, `bt_bench_fw.c`, `src/main.c` | `mode=hp`: stages scan / connect / tone / player with per-second stats; `hp_tone_hz=0` alternates 440/880 Hz; player stage defaults to the first recording. |
| Host scenario S | `tests/bt_host/test_headphones.c` (`test_bt_host_hp hps`, in `make test-bt-host`) | Fake headset: L2CAP acceptor, SDP server (A2DP sink, AVRCP CT and TG records), AVDTP acceptor (SBC sink, delay report), media receiver (RTP/SBC checks, vendored SBC decoder, pacing), minimal AVCTP/AVRCP. |

## Host results (`test_bt_host_hp hps`, ASan/UBSan, 120 checks, 0 failures; scenario G 20 checks)

After the second review round (table below) S also runs S5b, S5c, S6b and S8b; the two frozen-peer teardowns of the
run (S8b's escalation, S10) left 31 blocks / 3392 B together (known leak 13); since patch 0043 (STEP10 A6) they
leave 1 block / 32 B (btc's resident profile queue, allocated once), bound 1 block / 64 B, with AVCTP up in S10.


- S1 start → READY → stop: 213 ms teardown, heap/tasks/timers back to the baseline.
- S2 discovery: 3 devices, 2 audio-class, the headset named.
- S3 pick + pairing: Just Works accepted once (window + gate), one pairing, A2DP SDP, AVDTP discover / caps / set
  config / open; 48 kHz chosen from SEID 0 (peer 44.1|48, max bitpool 53 → configured ≤ 35); delay report 150.0 ms
  reaches the pacer; `bt_hp_bonds.bin` written; last headset stored.
- S4 tone (16 kHz mono → 48 kHz): 375.5 SBC frames/s (want 375.0), fpp 10, packets ≤ MTU, RTP sequence and
  timestamps contiguous, 0 decode errors, 1 kHz share of the decoded signal 1.000, 0 pads, `tx_lost` 0.
- S5 remote SUSPEND → `REMOTE_SUSPEND` player event; demand START resumes.
- S6 AVRCP: PLAY/PAUSE/FORWARD → player keys; absolute volume: GetCapabilities, registration, INTERIM, CHANGED (90)
  → `bt_vol` 90 and re-registration; vol31 10 → SetAbsoluteVolume 41.
- S7 link drop → `LINK_LOST`, reconnect at once with the stored key (no new pairing).
- S8 NOCP stops while streaming → stall at ~800 ms, `STALLED` event, 0406, reconnect.
- S9 headset lost its key, window closed → Just Works refused by the hook, no link.
- S10 stop while STARTED with a frozen headset (nothing answers, LMP detach never completes): 641 ms, no hard path;
  a second start/READY/stop works (before patch 0039: A2DP deinit timed out and the second start FAULTED).

## Deviations from the design (and why)

1. **No `bt_session_core.c` split (H4).** The headphones session reuses phone mode's platform seam
   (`bt_xrec_plat_*`) and repeats only the ~40-line teardown loop; `bt_xrec_plat_set_mode()` adds the per-mode bond
   file, store reset and profile teardown. Phone mode's code path is unchanged apart from selecting its mode at start
   and refusing to start while headphones mode runs (`test-bt-xrec`, phone scenario P1-P20 green).
2. **Patches B and C are not in.** Headphones mode never enables page or inquiry scan (always non-connectable,
   non-discoverable), so it has no incoming connection to filter and nothing for the CoD name skip to save beyond
   BTA's name pass (each found device is named once after the inquiry). Phone mode does not yet deny bonded
   headsets (design §6.3): a headset paging the recorder in phone mode is refused by phone mode's own pairing policy
   (it cannot bond: Just Works bonds are removed there). `hp_pscan` is parsed and ignored (logged).
3. **0406 on a credit stall goes through `btsnd_hcic_disconnect()`** (Bluedroid's HCI layer: hciT stays the single
   producer for `bt_ctrl`). `BTA_DmCloseACL` is declared by this Bluedroid but not implemented (link error in the
   host build).
4. **`AUDIO_CFG` arrives before `CONNECTED`** (no audio MTU yet), so `hp_tx_set_cfg()` refused it; the session keeps
   the CIE and applies it again at `CONNECTED` (`cfg_ok=1` in the log). Found by S3.
5. **No `bt_ctrl_rnr_pending()`.** A pick waits for `DISC_STATE stopped` and for `bt_ctrl_inquiry_active()` to clear,
   at most 1 s more, then connects.
6. **Settings in their own file** (`bt_hp_cfg.bin`) rather than keys in `bt_hp_bonds.bin`: that file is Bluedroid's
   BTS1 store image, only loaded while the stack runs; the settings screen needs the output mode with BT off.
   The Paired menu lists only current headset bonds. The name cache cannot authorize a connection.
   Selecting a row checks the displayed address against the bond list again. A switch waits for link
   teardown before paging the new address with pairing disabled. Only CONNECTED replaces the default.
7. **PCM ring from the heap (16 KiB) first**, the DAC slot buffer only if that fails: with the ring in the DAC's buffer,
   output mode Both cannot run the DAC.
8. **Numeric comparison** (a headset with a display): accepted automatically for the picked device inside its window;
   no prompt.
9. **AVRCP subset:** FAST_FORWARD/REWIND (scrub) are not mapped; FORWARD/BACKWARD map to the player's seek actions (next
   file in Track skip mode, ±seek otherwise, as the arrow taps); keys outside the player are ignored (design: PLAY on
   Home resumes the last file) and dropped when the next file starts (`bt_hp_player_begin`). PAUSE and STOP only pause
   (never a resume: a wear sensor's take-off PAUSE taken as a toggle started a paused file, field log 2026-12-03);
   PLAY resumes; while playing it pauses only for a headset that never registered our playback status (one-button
   headsets that always send PLAY), else it does nothing (`BT_HP_KEY_RESUME`: a wear sensor's put-on PLAY after a
   resume on the device). Our TG reports the player's
   playback status (PLAY_STATUS_CHANGE notification and GET_PLAY_STATUS, Bluedroid patch 0052), so the headset
   sends PLAY or PAUSE from our real state (design §6.6).
10. **Idle:** suspend after 20 s without real audio; the 10 min idle disconnect is not implemented.
11. **Player:** writes stereo (mono pass-through not used yet); the volume overlay keeps its HP/SPK label.
12. **Headphones mode starts when the Headphones screen opens** (and reconnects then), not at boot.
13. **Frozen-peer teardown leak: fixed by patch 0043** (STEP10 A6). AVDTP's stream and signalling blocks (and
    AVCTP's link block) of the dead link kept their fixed_queues (16 heap blocks, ~1.7 KB on the host) until reboot;
    `AVDT_Deregister()` / `AVCT_Deregister()` now free them.
14. **Bench:** the tone goes through `aout` (Audio output forced to Headphones for the run), -9.5 dBFS; stats every
    second for 15 s, then every 15 s (the 4 KiB log capture); the player stage plays one file once.

## Review fixes (second review round)

Each host-testable one has a check that failed before the fix (scenario S unless noted; `make test-bt-host`).

| Finding | Fix | Test |
|---|---|---|
| Release `BT=1` images (rows `0401/0402/0405/0408` refused) showed a 0-device search and an endless `CONNECT_FAIL` | `bt_hp_scan` / `bt_hp_connect_addr` fail at once with `BT_HP_MSG_UNSUPPORTED` ("Not in this build"), no reconnect schedule, `ready ... hp_rows=0/1`. Headphones tests needed `BT=1 BENCH=1 HP_GATES=1`; since 2026-11-25 every `BT=1` image forwards the rows (sessions 7-9 passed) | scenario G (`test_bt_host hpgated`, rows refused) |
| The headphones stop switched to phone mode before its final bond flush: `bt_hp_bonds.bin` content was written to `bt_bonds.bin` (Bluedroid's disable always dirties the store) | flush first, then switch; `bonds_write` writes the file of the mode whose bonds the RAM store holds (`s_store_mode`), firmware and host platform | S1: no `bt_bonds.bin` after a headphones stop |
| `config_finish` evaluated the M2.3 gate (entropy mutex) inside `bt_xrec_plat_lock()` (a critical section on target) | gate computed outside the lock | S1: the host lock counts gate calls made inside it |
| Our SUSPEND (REC switch, idle) counted and reported as a remote suspend (the ext-codec source acks SUSPEND before it reports the audio state, so `mc_out` was already clear) | `suspend_pending` set under the lock in `mc_issue`, consumed in `a2d_cb` (`audio SUSPEND ... ours=1`) | S5b |
| START failed for good was sticky until the link dropped (play pressed later: silence, frozen position); demand START bypassed the 500 ms retry delay | retry only from `ready_poll` at `start_retry_at`; a failed send or an unacknowledged START counts as an attempt; after `BT_HP_START_COOLDOWN_MS` (2 s) new demand (play press) or a still-waiting unmuted player starts again; STARTED without an armed tick is a final failure (SUSPEND + `START_FAILED`) | S5c (headset rejects START twice) |
| Keys / player events queued while no file played (menu presses, LINK_LOST, suspends) acted on the next file | `bt_hp_player_begin()` drops them; the player calls it when a file starts on the headset route | S6b |
| `BT_HP_KEY_TOGGLE` never produced; PLAY dropped while playing, PAUSE while paused | PLAY/PAUSE → TOGGLE, STOP → PAUSE; the key decision is logged. **Replaced 2026-12-03** (field log: a wear-sensor headset's PAUSE taken as a toggle resumed a paused file): PLAY → PLAY (resume; while playing a toggle), or RESUME once the headset registered our playback status on the connection (playing at 1x: nothing), PAUSE/STOP → PAUSE (pause only), TOGGLE removed, playback status reported (patch 0052) | S6, S6c, S6d; `test_player_bt` wear sensor |
| VOL passthrough changed `bt_vol` by 4 and pushed a player key (double); the player's volume went stale after headset-side changes | passthrough is only a player key; the player follows `bt_hp_vol31()` every loop on the headset route | S6 (the player part has no host test: no BT `test_player` variant) |
| Stall escalation turned headphones mode off (design §4.6/Q7: restart and reconnect) | stop + `bt_hp_start()` again in the same poll (reconnect from backoff step 0), at most once per 5 min (`BT_HP_AUTO_RESTART_MIN_MS`); an explicit stop cancels it | S8b (0406 never completes) |
| Connect timeout / disconnect could not cancel a first connect (no handle yet) | cancel by address (`esp_a2d_source_disconnect`, deprecated upstream, the only form without a handle); until the abandoned connect reports (or 30 s) no new connect starts; a late `CONNECTED` for another target (or after a user disconnect) is closed; `connect_now` never pages while a link exists | not host-tested (needs a page/pairing that stalls > 30 s, which the fake ROM cannot model) |
| AVRCP CT commands used the A2DP handle (invalid before A2DP `CONNECTED` on headsets that open AVCTP first) | the CT connection's own handle (`ct_hdl`) | not host-tested (the fake headset opens AVCTP after AVDTP) |
| Role Change before Connection Complete was lost (linkinfo `role=M` while slave) | kept for the paged/accepted address and applied at Connection Complete | `test-bt-ctrl` `hp_link_view_early_role` |
| `pkt_type` in linkinfo is always 0 (040F REJ) | linkinfo also logs `req_pt` / `allow_rs` (our 0405) and the peer's `edr` / `slots35` (event 0x0B) | `hp_link_view_early_role` |
| Recipe deleted the bond between stages; `hp_pick=first` could pick a phone/PC | recipe split (bond kept), `hp_pick=last` (stored headset); `bt_bench_hp_pick`: AV major class only, headset types first | `test-bt-port` (`test_bt_bench`) |

## Third review round (audit of be8db84 + merge review of `integ/bt-all-local`)

| Finding | Decision / fix | Test |
|---|---|---|
| Merge #1: output mode Both, the speed dial silent (8x+) or at its end: nothing calls `pump_dac()`, the speaker misses the tail (click instead of the fade), plays ~150 ms of stale audio when the dial turns audible, and `scrub_stop` drops the rest | `aout_queued_frames()` pumps the DAC in Both and reports the later of both outputs (headset queue vs tap + DAC queue); the silent branch, `scrub_done` and `scrub_heard` all ask it every loop pass (1 ms wait). The suggested drop of the tap when the dial turns audible is not needed (and would desync): the tap now drains as the headset does | `test_audio_out` "BOTH drain without writes" (before: 12943 of 21135 frames reached the DAC, queued 0 early) |
| Merge #2: a link event and NEXT/PREV (or PLAY/TOGGLE) in one loop pass start the dial / resume on the dead or suspended link | an event that pauses the player (link lost / stalled / remote suspend / START failed, or headphones mode stopped) drops a play/pause or seek action of the same pass (`PLAYER_DROP_RESUME_KEY`) | none (no BT=1 `test_player`) |
| Merge #3 = audit bug 2: Both + absolute-volume headset: the DAC (speaker / jack) at level 31 | `aout_set_volume_split(dac, bt, dig)`; the player gives the DAC its volume and the headset unity only while absolute volume is on (`PLAYER_SET_VOL`). A jack edge on the headset route keeps `bt_vol` instead of loading the jack/speaker volume for one loop | `test_audio_out` split volume |
| Audit bug 1: packets one byte over the MTU | **rejected**: `ESP_A2D_CONNECTION_STATE_EVT`'s `audio_mtu` is the peer MTU less the RTP header **and** the 1-byte SBC header (`btc_av.c` `BTC_AV_AUDIO_MTU_RESERVE`; scenario S logs `mtu 829` for peer MTU 842), the bound `btc_a2d_src_audio_mtu_check` applies | `test_hp_tx`: an MTU that is an exact multiple takes that many frames and no packet exceeds it |
| Audit 2: a refused send paused the tick until a STARTED that a started stream never gets (frozen player, no toast) | no pause: the packet is freed (its real frames stay unheard), the next tick goes on; refusals lasting `stall_ms` raise the stall event (rewind snapshot, the session's stall path) | `test_hp_tx` refusal cases (before: no event after a lasting refusal) |
| Audit 3: ring seqlock instead of a consumer acknowledgement | recorded (design §19.6) | TSan stress (`BT_A2DP_H0_H1.md`) |
| Audit 5a: a refused SUSPEND (REC switch, idle) left the stream STARTED, sending silence | retried up to `BT_HP_SUSPEND_RETRIES` (3) times `BT_HP_SUSPEND_RETRY_MS` (1 s) apart while STARTED and no new audio / demand since the refusal; log `SUSPEND refused retry=.. n=..` | none (the fake headset cannot refuse SUSPEND) |
| Audit 11: tone stage logs `bp=35` while 24 is on air (speech bitpool, 16 kHz source) | per-second `BENCH hp` line adds `bp_eff` (bitpool on air) and `Bps` (SBC payload bytes/s); the `stream` log adds `speech_bp`; recipe: `hp_speech_bp=0` for a throughput run at the max | build only |
| Audit 7: stale "patch E is not in yet" comment | comment updated | - |
| Audit "smaller": tick not stopped before a local SUSPEND | recorded (design §19.6) | - |
| Audit items 1, 4, 6, 8, 9, 10 | implemented, no change | - |

**Deferred** (one line each):
- Held-packet resend after a refused send (audit 2): the stall path now bounds it; a refusal needs a heap
  node-allocation failure or a handle mismatch, watch `lost` in the bench line.
- REC → disconnect after the SUSPEND retries (audit 5a): needs a REC-aware session flag and a reconnect policy for
  the end of the recording; headsets rarely refuse SUSPEND (design Exp 4h).
- Unasked STARTED after the 5 s START no-ack timeout (audit 5b): needs the stack to send STARTED > 5 s late; fix
  when seen on silicon (SUSPEND it after ~500 ms).
- Just Works hook allows when the session is gone (audit 6): **done in step 10** (review STEP10 C4/A3): the hook
  refuses unless a headphones session is open; phone mode never kept a Just Works key anyway.
- Patch E backstop (`btc_av` state reset at deinit, new patch 0040): still deferred (only a headset frozen during a
  stop reaches it, and 0039 covers the stream stuck closing). Refusing `bt_hp_start` after `job_rc=5` (audit 7):
  **done in step 10** (review STEP10 C14: `s_restart_required`, cleared only by a reboot).
- `mc_issue` clearing both pending flags on a send error: harmless (one command outstanding at a time).

## Integration with the local features (`integ/bt-all-local`: BT + `test/main-combo`)

`test/main-combo` (backlight fade, `.autoplay` folders + position memory, speed dial, screen transitions, idle-key fix,
Settings > Headset button test) merged on top of the BT branch. The BT=0 image stays byte-identical to
`test/main-combo`'s (FIRM CRC-16 0xA3BB): every BT-side hook is a macro that folds to the old call for BT=0.

- **Settings rows** (`include/openfw_ui.h`; row indices are UI-only, nothing persisted is indexed by them):
  originally 0..9 fixed (mic gain .. USB disk), then 10 Audio output, 11 About, 12 Headset button test (`UI_SET_COUNT` 13); **current layout** (automatic mic gain removed the manual row and added `Auto sync` / `Auto off`): `0..8` fixed (`Sound`..`USB disk`), then BT=1 release/bench: `9 Audio output`, `10 Auto sync`, `11 Auto off`, `12 About`, `13 Headset button test` (`UI_SET_COUNT` 14); BT=0 and BT=1 `HCI_PROBE=1`: `9 About`, `10 Headset button test` (`UI_SET_COUNT` 11). `UI_SET_ROWS` / `UI_SET_ROWS_STR` are gone (`UI_SET_COUNT`, `UI_SET_ROW_ABOUT`, `UI_SET_HSPROBE`, optional `UI_SET_ROW_AOUT`, `UI_SET_ROW_AUTO_SYNC`, `UI_SET_ROW_AUTO_OFF`).
- **Player**: every speed-dial path writes, flushes, mutes and counts through `aout_*` and `PA_SET`, so Headphones
  and Both work. The silent clock (|speed| >= 8) starts once `aout_queued_frames()` is 0; on the headset route that
  includes the latency term, which drains within the delay estimate after the last real frame, so the clock starts
  ~150-250 ms later than on the DAC. Nothing is written while silent: `hp_tx` sends silence, and after
  `BT_HP_IDLE_SUSPEND_MS` (20 s) of it the session suspends; the next audible grain or 1x audio demands START again.
  The speed dial is a lasting state now (not a hold), so link lost / stalled / remote suspend / START failed and
  "headphones mode stopped" end it at the heard position before pausing, and starting the dial from pause on the
  headset route is refused like PLAY when no stream is ready ("Headphones not connected"). Such an event also drops
  a play/pause or seek key of the same loop pass. In Both, the DAC keeps being fed through `aout_queued_frames()`
  while the dial is silent or ending (third review round).
- **AVRCP keys**: FORWARD / BACKWARD = one fresh RIGHT / LEFT press (`keys.repeat` cleared): with the "Speed" skip
  setting one speed-dial step (1x -> 2x, ...; at another speed toward it), with "Track" (or FORWARD at the end) the
  next / previous file. PLAY = OK (resume; while playing pause; at another speed: back to 1x, playing). PAUSE / STOP
  (`BT_HP_KEY_PAUSE`) pause only: during the dial they leave it at the heard position and pause; paused or at the end
  they do nothing.
- **Headset button test on BT=1**: the 16 KiB log does not fit `.bss_hi` next to the BT bench / link-view buffers,
  and the heap floor stays. BT=1 images keep the log in the experiment output buffer (`.exp_out`, 0x00858000, idle
  outside a USB experiment run; a probe overwrites an undumped experiment output); BT=0 keeps its `.bss_hi` buffer.
  The probe loop now waits with `OPENFW_TASK_WAIT()` and keeps polling a background headphones session.
- **SysTick**: `lcd_backlight_fade_tick()` runs before `openfw_rtos_tick()`; it only rewrites the PWM3 duty and the
  task side arms a ramp with `s_fade_n` cleared, so the RTOS tick ownership does not change it.
- **Transitions**: `UI_SCR_LIST` maps to the Settings page (depth 1): Home -> Bluetooth pushes forward, Phone mode
  (BT page) forward, back to Home backward; Bluetooth choice -> Headphones pushes forward through `ui_model_nav`.

## First silicon runs (2026-11-25, laptop BlueZ as the sink; `docs/BT_HW_RESULTS.md` session 7)

- Worked at once: inquiry (13 results) + name pass, `0405` page as master (link in 150 ms, `role=M max_slots=5
  edr=3`), AVDTP 48 kHz SBC bp35 (on air `bp_eff=24` for the 16 kHz tone), ~375 frames/s, ~49 pkts/s, ~23 kB/s,
  lost/drop/pads/allocf 0, AVRCP CT/TG with absolute volume, teardown 217 ms idle / 647-658 ms with the link up.
- Pairing as initiator fell back to legacy PIN: the ROM keeps one "remote page 1" slot per link, and Bluedroid's
  page-2 `041C` overwrote the host-SSP bit its initiator decision tests (`docs/BT_ROM_HCI_MAP.md` §12). **Patch 0040**:
  read ext features up to page 1 → SSP Just Works. **Patch 0041**: our initiator IO capability reply asks for general
  bonding (BlueZ dropped the no-bonding key at disconnect). Host: the fake ROM models the slot and the decision
  (`fake_peer_cfg_t.rom_auth_decision`); `test_bt_host_hp hps` S3 pages a `max_page` 2 headset and checks SSP, one
  page-1 read, and `auth_req` with the general-bonding bit; `test_bt_host phone` P2 checks the responder reply is
  unchanged (`auth_req` 0x00, no PIN request). Without 0040, S3 gets `E464` and the connect fails; without 0041,
  `auth_req` is 0x01.
- Bench additions: HCI trace notes in `HP_GATES` bench images (`BT_CTRL_HCI_TRACE`, 64 notes; `test-bt-ctrl` builds a
  third variant with it), `hp_pin=1` (answer a legacy PIN with 0000, diagnostic), the player stage's time limit (the
  player blocked it: a 120 min recording outlived `secs`; the player's UI tick now drives the bench and injects BACK
  through `keys_inject()`, called only in bench images; the default image is unchanged).
- Open: no laptop recording of the stream yet; PipeWire showed the bluez card in `audio-gateway` with no A2DP source
  and the transport idle during the player stage (unexplained). Not yet with real headphones.
- **Player starved the ring** (`stage=player`, `/cassini/cassini-final-moments.wav`, IMA ADPCM 16 kHz mono):
  `pads=5..17` of ~47 packets/s, while `stage=tone` (16 kHz mono through the same aout -> ring -> x3 -> SBC path)
  had 0. Cause: the player never called `aout_set_src_channels()` and always expanded mono to stereo, so the ring was
  stereo (4096 frames = 256 ms instead of 8192 = 512 ms) and the BTC tick ran the 24-tap x3 FIR on two channels
  (about 23 M vs 12 M cycles/s at 96 MHz from XIP: `hp_rs_process` inner loop 6 instructions per tap). The tone stage
  sets a mono ring. With the extra BTC load the app task (priority 1) went unscheduled for 300-480 ms at a time
  (the stats line's stale `now`: 216..560 SBC frames per "second", 329 frames/s on average instead of 375, so BTC
  itself lost credit too), longer than the stereo ring. Fix: the player sets the ring's channel count per file and
  writes mono to the headset unexpanded (BT=1 only; `docs/BT_A2DP_DESIGN.md` §3.1 "Mono", the open "mono
  pass-through" item). `test-bt-hp` runs `tests/test_player_bt.c`: BT=1 `player.c` + `audio_out.c` + `hp_sink.c`,
  a real-time 48 kHz packet consumer, the app task out 400 ms each second: 0 mid-stream pads (12 without the fix).
  The bench stats now take the clock, not the player's loop-top time, and add `hp cpu` (idle / BTC / app permille,
  late and run ticks per interval) to tell CPU load from a producer stall on the next run. Stereo files keep a
  256 ms ring (44.1 kHz stereo: 93 ms); a 32 KiB ring is the next step if they starve too.
- **Second run (image 0x6A0C, same file)**: pads 0 everywhere, but the stream ran at ~89 % of real time (~335 SBC
  frames/s; the laptop capture drifted: capture 20/35/50 s = source 17.5/30.6/44.0 s). `hp cpu`: idle 0-12 permille,
  BTC 420-476, app 48-120, late 0-7 per interval: ~45 % of the CPU outside BTC and the app, and BTC itself at
  ~117k cycles per SBC frame (resampler + encoder, ~50k instructions) from XIP. Changes:
  - `sl6801_firm.ld` `.bt_fast` (BT=1 only; empty and CRC-neutral at BT=0): `hp_sink.o` and the SBC encoder's
    `sbc_analysis.o`, `sbc_dct.o`, `sbc_enc_bit_alloc_ste.o`, `sbc_encoder.o`, `sbc_packing.o` text (7.4 KiB) run
    from SRAM at the start of RTOS_HEAP_LO (the high heap region keeps its 32 KiB floor; heap total -7.4 KiB),
    copied by `startup.c` `bt_static_init()`. Same idea as the UI's hot code in `.data`. `test-qemu-bt` (T_HPCORE)
    runs the encoder and resampler from there against the host golden.
  - Bench: `hp cpu` adds `btc_us_sbc` (BTC us per SBC frame), `irq26`, `ui_fr` / `ui_us` (CPU1 frames and the last
    render time; CPU1 is outside the FreeRTOS accounting) and `xip` (flash mode); `hp tasks` lists every task's
    permille and `other` (1000 - sum; FreeRTOS charges ISRs to the interrupted task, and the busy ISRs, SysTick and
    the IRQ 26 top half, are short and in RAM). Run `stage=tone` as well: its `hp tasks` line is the baseline the
    player stage's extra load is measured against (CPU1 UI and SD reads only happen in the player stage).
- **Third run (image 0x2046, the user's headset 08:C8:C2:82:6C:EB, sink caps `cie=0x3502FF3F`, max bitpool 53)**:
  pads 0, 362.8 SBC frames/s (96.7 %: a hiccup every ~5 s), late 0-6 per interval; per mille: idle 15-74, BTC
  325-385 (`btc_us_sbc` 867-1085), bt_ctrl 208-327, app 126-296, BTU 55-93, hciT 27-60, bt_dlv 12-23; irq26
  ~1700/s. Changes:
  - **Resampler** (`hp_sink.c`): the exact 3x dot product runs as 12 `SMLADX` dual MACs on a 32-bit accumulator
    (bit-exact: every partial sum is bounded by 58580 x 32768 < 2^31; `test_hp_sink` checks the bound and both paths
    against an int64 model at full scale, and a qemu-arm run of the ARM path gave 0 mismatches), plus a mono loop
    with the state in locals. Instruction count of the BTC per-frame path (hp_sink_pull + SBC encode, qemu-arm
    `-one-insn-per-tb -d exec`, harness in the session scratchpad): 55.7k -> 36.2k at bitpool 24 (resampler 26.6k ->
    7.1k); at bitpool 53 42.0k (EncPacking 5.1k -> 10.1k, bit allocation +0.8k).
  - **bt_ctrl**: the IRQ 26 bottom half, ROM kernel dispatch, the ROM heap / lock / EM / rand hooks, the ACL and
    event paths and the bt_ctrl / bt_dlv task loops (`BT_FAST`, `bt_rom_if.h`) join `.bt_fast` (17.5 KiB in all,
    heap -10 KiB more: the player stage's heap low point was 37.9 KB). The per-IRQ statistics loops walk set bits
    only. New `hp ctrl` line: runs, run_us, rom_isr_us (irq_service), rom_ke_us (ROM kernel dispatches incl.
    TASK_HCI upcalls), glue_us (the rest), disp, us_run, so the next run shows how much of bt_ctrl is the ROM.
  - **Late ticks**: `HP_CREDIT_TICKS` 2 -> 4 (bench default too): a tick held up < 80 ms keeps its credit, so the
    stream no longer loses 3.3 % of real time to late ticks; bursts stay <= 2 packets per tick.
  - **Quality**: SEPs advertise max bitpool 53 (`HP_MAX_BITPOOL`; bench default 53), `HP_SPEECH_BP` 0 (16 kHz
    sources go out at the negotiated max instead of 24; bench default 0). At 53: 119-byte frames, 7 per packet with
    an 882-byte MTU, ~54 packets/s, ~357 kbit/s.
- **User reports (same day, after merging integ/bt-all-local 4ecc022)**:
  - *Names*: a headset whose name BTA's name pass missed stayed a MAC (search list, Forget row, `bt_hp_cfg.bin`).
    The session now asks itself (`esp_bt_gap_read_remote_name`, one at a time, `rn_poll`): after a search, every
    audio device without a name (only with no link and no search running: each is a page); after CONNECTED, the
    connected headset over its link when its name is unknown. `READ_REMOTE_NAME_EVT` updates the list, the target and
    the remembered headset (`bt_hp_cfg.bin` saved only on a change; log `name saved`). Host: S2 fails the headset's
    first name request (`fake_peer.name_fail_n`) and wants the name in the list; S11 picks HP-Disp by address (no
    search) and wants it remembered as "HP-Disp" (both fail without the change).
  - *Forget / no key*: a reconnect to the remembered headset now first checks that a link key is stored
    (`esp_bt_gap_get_bond_device_list`); without one (or after an authentication failure with no key) reconnects stop
    and the screen says "Pair headset again" (`BT_HP_MSG_PAIR_AGAIN`, `UI_BT_STR_HP_PAIR_AGAIN`, English for now,
    `TODO(i18n)`) until the user picks a headset. Forget also closes a connect to that headset still under way when
    it reports (it was remembered again by CONNECTED). Host S13a removes the remembered headset's key behind the
    session's back: PAIR_AGAIN, no page for 12 s (before: paged again at each backoff step); S13b re-pairs, Forgets:
    no remembered headset in RAM or in the saved settings, bond gone, no reconnect.
  - *Play with output Headphones and no headset*: the player's "Headset not connected" toast expired at once on the
    list screen (main.c times toasts by `g_toast_until_ms`, which the player cannot set): `hp_player_toast_keep()`
    (BT=1 only) gives it 2 s. Output Both with no headset now shows "No headset: speaker" (`UI_BT_STR_HP_SPK_ONLY`,
    `TODO(i18n)`) while the speaker plays. `test_player_bt` checks both (the Both toast fails without the change; the
    list-screen timing is main.c and not host-tested).

## Path audit (2026-12-02, on `ec01eb3`)

Every row has a host check that failed before the fix (scenario S in `make test-bt-host` unless noted). None of it ran
on silicon yet.

| Finding | Fix | Test |
|---|---|---|
| A headset that no longer accepts our key (reset, un-paired on its side) was paged for ever (0/3/10/30/60 s) and the screen and the play toast said "Connection failed": since patch 0042 Bluedroid keeps our key after a failed authentication, so the "no stored key" test that raises `BT_HP_MSG_PAIR_AGAIN` never fired | two reconnects in a row whose authentication fails with the key stored (`s_rc_auth_fails`, kept across the session a play press starts) stop the reconnects with `PAIR_AGAIN` (`reconnect stopped: pair again why=the headset refused the stored key`); the key stays, so a play press or the status row still tries it; the A2DP close that follows no longer replaces the message with "Connection failed" | S9 (before: last message 7, `reconnecting` 1) |
| A second credit stall whose `0406` does not complete, inside `BT_HP_AUTO_RESTART_MIN_MS` (5 min) of the first one's restart, ended headphones mode (FAULTED, off): nothing reconnected when the headset came back in range | no second restart, but the session stays up and waits up to `BT_HP_STALL_DEAD_MS` (45 s from the stall) for the ROM's own Disconnection Complete (supervision timeout), then reconnects as after any link loss; only after that bound does it end as before | S8c (before: state FAULTED at 8 s) |
| The player asked for audio while our own SUSPEND was in flight (play pressed as the 20 s idle suspend goes out, a new file, the speed dial turning audible): the stream still counted as STARTED, so nothing was started, and once suspended the full ring made `aout_write()` take no frames and ask no more. The player "played" into a suspended stream (frozen position, silence) until pause + play | the demand is remembered (`start_after_susp`) and STARTs the stream when our SUSPEND completes, if the player still waits (unmuted, audio in the ring); not after the headset's own SUSPEND | S5e (before: suspends +1, STARTs +0, 0 packets) |
| A `bt_hp_bonds.bin` that every start rejects (corrupted on the card, another store version) was never loaded and, because of the write hold, never replaced: each new pairing was lost at the session's stop and the next start said "Pair headset again", with no way out on the device | a pairing the user makes on purpose (picked headset, open window) lifts the hold (`bt_store_hold_release`) and writes the store; the empty store of a start still never replaces the file (S12a/b) | S12d, `test_bt_store` |
| A headset that stayed connected after playback held a queued phone sync for as long as it stayed on (owner test 2026-12-02): the background sync cannot start while headphones mode runs, and headphones mode ended by itself only after 3 min without a headset | home loop (player, headphones screen and Bluetooth menu closed): sync queued, headset connected, stream suspended, no recording, for `OPENFW_BT_HP_YIELD_QUIET_MS` (60 s, restarted by a key press) -> headphones mode stops (`BT hp idle: connected headset released for the queued phone sync`) and the sync starts; the next PLAY reconnects the headset through the auto-connect. A session without a headset keeps its 3 min reconnect window. `810dcbf` had removed an earlier yield (5 s without a link, 30 s with one, and at every REC start); this one never fires without a link, inside the player or during a recording | `test_core` (policy), e2e `T4-13` (`idle_yielded`; before: headphones still on at 70 s) |
| S5d failed on every run at `ec01eb3` ("cycle 2 no START_FAILED"): the test cleared the event after a `WAIT(0, cooldown + 300)`, which lasts longer than its count; cycle 2 (started by the session itself at the cooldown) had already reported | test only: the event is taken from the end of cycle 1, the wait runs on the session's clock (`WAIT_CLOCK`) | S5d |

Reported, not changed (product decisions): output mode `Speaker` (the default) never uses a connected headset and
nothing sets the mode when a headset is paired; mode `Headphones` never falls back to the speaker (no headset, low
battery, BT fault: a toast, no audio); mode `Both` pauses on a link loss and refuses play until the file is opened
again; headphones mode is never connectable, so a headset switched on later is only found by our next page (backoff up
to 60 s, or the next play press); while a recording runs a connected headset still keeps the sync waiting. **The
first three were decided and built on 2026-12-02: next section.**

## Output follows the headset (2026-12-02, on `bd9bde2`)

Owner decision: "pairing a headset switches output to it, and a missing headset falls back to the speaker with a
message", with a privacy rule that is not negotiable: **audio never moves from the headset to the loudspeaker by
itself.** None of it ran on silicon yet.

| Case | Behaviour | Code |
|---|---|---|
| A headset is paired (picked, Just Works accepted in its window) and its A2DP connect succeeds | output `Speaker` becomes `Headphones`, saved in `bt_hp_cfg.bin` like the Settings row, at the same moment the headset becomes the remembered one; `Both` stays (it already plays to the headset). A pairing whose A2DP connect then fails (the headset busy with another source, the link dropped) changes nothing. A reconnect never changes the mode, so a mode set by hand is kept until the next pairing or Forget | `bt_hp_bluedroid.c` `on_auth` marks the pairing, `on_a2d_conn` CONNECTED applies it (`pairing_selects_output`); `main.c` `hp_out_mode_sync()` (headphones screen, every play press) |
| Forget | output back to `Speaker` (no headset left), saved | `bt_hp_forget` |
| Play, output `Headphones`, headset not reachable (none remembered, off, out of range, key refused, BT refused for low battery, BT fault this boot, the connect bound) | the file plays on the fallback: the wired jack when plugged, else the speaker, with `No headset: speaker` (`UI_BT_STR_HP_SPK_ONLY`, 18 languages); the session the attempt started stays up and keeps reconnecting (backoff 0/3/10/30/60 s). When the user must act, the toast says that instead: `Pair headset again` (`UI_BT_STR_HP_PAIR_AGAIN`), or `Not in this build`; then no reconnect will run, so a session the press started is stopped | `main.c` `hp_auto_connect_for_play` (`aout_set_fallback_ok(1)`, `ac.fallback`, `openfw_player_fallback_reason`), `bt_hp_autoconn.h`, `audio_out.c` `aout_start` |
| The headset connects while a file plays on the fallback (output `Headphones`), or comes back in output `Both` | the file moves to it at the heard position (playing or paused as it was), `Headphones connected` (green); no key needed | `player.c` `player_reroute` |
| The link drops (or the session stops: BT off, fault, low battery) while the headset plays, output `Headphones` | pause at the heard position, `Headphones disconnected`; the reconnect goes on. **The speaker never starts without a key on the device.** Play (OK with the display on) then starts the fallback at that position, and the file moves back to the headset when it reconnects. Refused (`Headset not connected`): OK on the dark display (pocket lock), a dial / jump / track key, and the headset's own AVRCP PLAY / pause button (many headsets send PLAY as they reconnect, AVCTP before A2DP; a press during a stall). AVRCP keys queued before the loss are dropped with the link (`on_link_down`) | `player.c` play-press guard (`act_from_hs`) |
| Output `Both`, link lost or stalled mid-file | the speaker goes on alone from the heard position (it was audible already), `No headset: speaker`; lost while paused: Play resumes on the speaker, also OK on the dark display (pocket lock: in `Both` the speaker is an output the user chose). Remote SUSPEND and START failed still pause | `player.c` event handling |
| Output `Both`, the session stops mid-file (low battery, BT off, fault) | the speaker goes on from what it had heard: the frames the headset ring's tap still held for the DAC go with the sink, `audio_out` counts them as queued (`lost_tap`) and the player restarts the DAC at the heard position (before the fix: a jump ahead of up to the ring, 8192 frames = 512 ms for 16 kHz mono) | `audio_out.c` `aout_bt_attach(NULL)`, `player.c` |

**The permission (`aout_set_fallback_ok`).** In mode `Headphones`, `aout_start()` takes the DAC without a headset
stream only while this flag is set. A play press sets it (main.c before the player, the player's OK); every start
that reaches the headset clears it. So a file that reached the headset can never be followed by speaker output
without a new press: an autoplay next file after a link loss at the end of a track is refused (`Headset not
connected`, the player returns), and the user presses Play. A file that started on the fallback keeps the flag, so
its autoplay folder continues on the speaker it is already playing on. The bench (`mode=hp`) clears it: it measures
the headset.

**How long the user waits** between Play and fallback audio (no fixed waits were added; each case ends on what the
connect attempt reports):

| Situation at the play press | Wait | Why |
|---|---|---|
| No headset remembered (mode set by hand), BT refused (low battery `< 3450 mV`, fault this boot) | 0 s | no session is started |
| Session up, the remembered headset has no stored key (`Pair headset again`) | 0 s, toast `Pair headset again` | `bt_hp_connect_addr` refuses at once |
| Session up, no link (reconnect backing off), headset off / out of range | one page timeout: 5.12 s | `BTA_DM_PAGE_TIMEOUT` 8192 slots, written to the controller at enable; the A2DP connect reports `CONNECT_FAIL` |
| Session up, a background reconnect already paging | the rest of that page, ≤ 5.12 s | `ac.fallback`: no second page (before: a fresh `connect_addr`, ~5 s more) |
| Session off, headset off | bring-up to READY (2-5 s on silicon, `docs/BT_HW_RESULTS.md`) + one page (5.12 s): ~7-10 s | the session's own reconnect at READY is the page |
| Headset on but refuses our stored key (also after `Pair headset again` for that reason: the key is kept and tried) | page + authentication, ~1 s | `CONNECT_FAIL` (or `PAIR_AGAIN` at the second refusal, then shown as the toast) after the auth failure |
| Stuck bring-up / connect (no report) | bounded by the existing guards: 18 s before READY, 31 s after READY | `BT_HP_AUTOCONN_START_TO_MS`, `BT_HP_AUTOCONN_READY_TO_MS` |
| Play after a link loss (paused in the player), output `Both` after a link loss or a session stop | 0 s | the fallback starts at once; the file moves to the headset when the background reconnect succeeds |

BACK during the wait cancels as before (and stops a session it started); the REC switch aborts as before.

**Unchanged on purpose:** the reconnect window after a link loss and the 3 min idle end (home loop), `Pair headset
again` after two refused keys, the idle headset release for a queued phone sync (T4-13), the pocket lock (the
fallback check only adds a refusal on a dark display), recording start during Bluetooth playback (the REC switch
exits the player as before). Not addressed: headphones mode stays non-connectable, so a headset switched on after a
failed connect is still found by the next page of the backoff (up to 60 s) or the next play press; while a file
plays on the fallback, that page moves the file to the headset.

**Tests** (each failed before the change unless marked):

| Test | Checks |
|---|---|
| `test-bt-host` scenario S (S3, S7, S13) | pairing selects `Headphones` and saves it (base: `S3: pairing did not select the headset as the output (mode 0, saved 0)`); Speaker set by hand survives the S7 reconnect; a re-pairing keeps `Both`; Forget saves `Speaker` (S13; on the base the run stops at the S3 failure first) |
| `test-bt-port` `test_bt_hp_autoconn` case 6 | fallback: a failed page keeps the session it started, no second page after a failed background reconnect, PAIR_AGAIN at once, BACK still stops, the bring-up bound holds (does not build on the base: no `fallback` field) |
| `test-bt-hp` `test_audio_out` `test_fallback` | `Headphones` without a stream: refused without the permission, the DAC with it (counted), the permission cleared by a start on the headset, a detach never yields the DAC, `Both` needs no permission (new API: does not build on the base) |
| `test-bt-hp` `test_player_bt` | play press with no headset -> the speaker plays the file with the toast (base: refused); EOF -> link lost -> Play plays again on the speaker (base: refused); **privacy**: link lost and session stopped while the headset plays -> 3 s without a key, the DAC never starts, then Play starts it at the heard position (base: the first half passes, Play is refused); an autoplay next file after the headset never starts the speaker (passes on the base too: it never fell back); fallback -> the headset connects -> the file moves, speaker frames + headset frames = the whole file (base: refused at start); `Both` link lost mid-file -> the speaker goes on without a pause, and lost while paused -> Play resumes on the speaker, then the headset joins again (base: paused / refused); pocket lock: OK on the dark display after a link loss starts no speaker (passes on the base too) |
| Review fixes (same day, each failed before its fix) | `test_player_bt`: a headset PLAY / TOGGLE after a link loss never starts the speaker (base: the speaker started); `Both` pocket OK after a link loss while paused resumes on the speaker at the position (base: refused); `Both` session stop mid-file restarts the speaker at its heard position (base: skipped 8192 frames); the connect attempt's reason replaces `No headset: speaker` for that file only. `test_bt_hp_autoconn` 6c/6c2/6c3: PAIR_AGAIN with fallback stops a session the press started, never one the user started (base: kept). Scenario S7: a headset key queued before the link loss does not reach the player (base: `TOGGLE 1`); S13c: auth OK + A2DP connect refused (the fake headset refuses the AVDTP channel) leaves `Speaker` and nothing remembered (base: `mode 1, saved 1`) |
| `test-host` UI gallery | `toast_player_spk_only`, `toast_player_hp_back` over the player in 18 languages (0 findings) |
| e2e T4-08, T4-13 (targeted) | BT background sync and the idle headset release unchanged (stubs gained the new `aout_*` calls) |

## The wired jack in output Headphones (2026-12-03, on `6ed3ee1`)

User request: "when it's playing, even if it's set to BT only, even if BT headphones are connected, as soon as I
connect a jack it should also play into the jack." Before this change, jack edges were ignored on the headset route
(R-14), so the jack stayed silent until the next file. Now a plugged jack is an output of its own in output
`Headphones`. The speaker is never part of it. Output `Speaker` and output `Both` are unchanged. None of it ran on
silicon yet.

| Case (output `Headphones`) | Behaviour | Code / test |
|---|---|---|
| Jack plugged while the headset plays | After the 30 ms debounce, and once the ring is refilled (the next pass after a write; at once while paused; forced ~330 ms after the plug), the jack plays too, from the newest frame. The headset stream is not restarted: no START / SUSPEND, no ring flush, no rewind, no pause. Speaker amp off. The app task spends ~50 ms in `audio_dac_start()`; the BTC tick keeps draining the ring meanwhile. In step with the headset where the ring allows it (16 kHz: worst 38.9 ms); roughly above 16 kHz stereo / 24-32 kHz mono on the 16 KiB ring (it depends on the headset's latency) the jack runs early, so that the headset keeps the whole ring (below) | `audio_out.c` `aout_jack_follow` (route BT → BOTH in place), `player.c` jack follow; `test_player_bt` "jack plugged mid-play" (one DAC start, 55 ms start cost, 0 starved packets, no flush, jack never ahead of the headset at 16 kHz, a 10 ms blip changes nothing), `test_audio_out` `test_jack_inplace` (48 kHz stereo on the 16 KiB ring: no pad PCM, no flush / drop / restart), `test_jack_alignment`, `test_jack_refill_gate` |
| The headset's share of the ring while the jack plays (review 2026-12-03) | The tap may trail the headset's reader (to keep the jack in step) only while the headset keeps 80 ms of the ring plus one tap chunk; otherwise the jack runs early, fed as fast as the DAC takes it, and a tap left too far behind drops the excess on the jack's side. Before: pinned at half the ring (output Both's cap), a 48 kHz stereo headset kept 10-43 ms and starved on every SD read over ~10-20 ms | `pump_dac`, `hp_trail_max`; `test_audio_out` `test_jack_share` (48 kHz stereo, 20 app pauses of 20 / 45 / 60 ms: headset pad frames 0 / 0 / 0, before 5376 / 25600 / 40960; the jack dry 0 / 177 / 388 ms, output Both 143 / 570 / 886 ms; 20 unplugs with a 25 ms `audio_dac_stop`: 0, before 3328), `test_jack_start_early` (from the file's first frame, nothing dropped), `test_jack_drift` (the DAC 2 % slow: the headset keeps >= 3584 of 4096 frames) |
| Play / resume / next file / reroute with the headset ready and the jack in | Headset + jack from the start (route BOTH). A rate the DAC refuses (e.g. a 20 kHz WAV): the headset alone, as without a jack | `aout_start` (`aout_set_jack`); `test_player_bt` "jack in at the start / resume / autoplay next file", `test_audio_out` `test_jack_routes`, `test_jack_bad_rate` |
| Jack pulled while headset + jack play | The jack stops, the headset plays on: no pause, no toast, no flush; the speaker stays off | `aout_jack_follow` (BOTH → BT in place); `test_player_bt` "jack pulled", `test_jack_inplace` |
| Headset lost (link lost, stall, BT off, fault, low battery) while headset + jack play | The jack goes on alone from the heard position at the level it had, toast `Headset disconnected`; the file moves back to the headset (and the jack) when it reconnects. The headset's own SUSPEND and a failed START pause both outputs, as in output `Both` | `player.c` Both / detach paths with `player_kept_dac_vol`; `aout_start` takes the DAC for the jack alone without a play press (`aout_jack_only`: wired headphones, not the loudspeaker); `test_player_bt` "headset lost" (link lost + back, link lost + pull, session stop + pull) |
| Then the jack is pulled with no headset | Pause at the heard position (`Headphones out · paused`, as on the DAC route). The route stays (muted, speaker amp off): the jack plugged again and OK resume on it, in the pocket too; a headset that comes back takes the paused file; OK with no jack follows the existing rules (the speaker on a device key with the display on; refused in the pocket and from headset keys) | `player.c` unplug pause, jack-only check, play-press path; `test_player_bt` "headset lost": 2 s without a key (paused, no speaker), then jack again + pocket OK → the jack alone; the headset back → it takes the paused file; pocket OK without a jack → `Headset not connected` |
| A device Play press with no headset and the jack in | The jack alone, without the fallback permission (it is not the speaker), so also on the dark display; pulled later it pauses | play-press path (`jack_alone`) |
| A file starts with no headset and no play press, jack in (an autoplay next file after the headset was lost) | The jack alone, toast `Headset not connected` | `aout_start`; `test_jack_routes` |
| Volume | One volume as in output `Both` (`PLAYER_SET_VOL`: the headset's `bt_vol`, its PCM gain at unity under absolute volume), but the jack's DAC level is `min(bt_vol, hp_vol)`. Why: in output `Both` the DAC takes `bt_vol`, and a headset at 100 % would put wired earphones at level 31 on the plug; `hp_vol` is the level the user last chose for that jack, so it is the jack's ceiling. The headset's level is the user's: the jack never lowers or saves it (review 2026-12-03: the first version lowered and saved `bt_vol`, and did it again at every file). Below `hp_vol` VOL keys and the headset's own volume move both; above it the jack stays at `hp_vol`. When the headset goes, the jack keeps the level it had | `player_jack_vol`; `test_player_bt` hp_vol 12 / bt_vol 18 → jack 12, headset 18 (gain 2988), no `bt_vol` write; hp_vol 25 / bt_vol 18 with absolute volume → jack 18, headset gain unity; hp_vol 12 / bt_vol 25: a VOL key moves the headset only, the headset turned to 8 takes the jack to 8, back to 30 the jack returns to 12, the next file keeps 30 |
| Speaker amp | Never on in output `Headphones` except on the fallback a play press allowed: not for route BOTH, not for the jack alone, not with no route (`aout_spk_ok`, behind every `PA_SET`) | `test_jack_routes`; every `test_player_bt` jack scenario counts zero amp switch-ons |

Output `Both` with a jack: unchanged, pulling it pauses both (`test_player_bt` "Both unchanged"). The `BT=0` image
is byte-identical to `6ed3ee1` (all changes are in `PLAYER_BT` blocks and `audio_out.c`), so `web_emu/openfw.wasm`
(a no-BT build) did not change. Memory (BT=1, with the review fixes, against `6ed3ee1`): XIP .text −224 B; .data
+16 B (`g_ao` state and three counters); .bt_fast +56 B (`pump_dac`'s early feed), so RTOS_HEAP_LO 56 600 → 56 544 B
(total heap_5 90 072 B, floor 77 824 B); .ram_boot 4 044 / 4 096 B and `_ebss_hi` 0x00866E1C unchanged. The
`BENCH=1` image links with total heap_5 78 288 B.

Not verified without silicon: that PB11 reads the plug reliably while route BT keeps the DAC idle (the bias is
kept by `keys_init` and `audio_dac_stop`, but no capture on the headset route exists); that `audio_dac_start()` in
the middle of an A2DP stream causes no audible glitch on the headset (host model: the BTC consumer keeps pulling
during a 55 ms start); how the jack and the headset sound together at 44.1 / 48 kHz on the 16 KiB ring, where the
jack now runs early by the headset's ring and latency (about 0.3 s).

Bench (`mode=hp`): the `tone` stage measures the headset alone (it clears the jack state the last file left in
`audio_out`); the `player` stage logs `BENCH hp play <file> jack 0|1`, and with a jack plugged that run plays the
jack too, which changes the headset ring's behaviour: unplug the jack for headset measurements.

## Not tested / open

- On silicon so far only with a laptop as the sink (above). Real headphones: role switch / packet types / slots,
  NOCP latency, CPU of SBC from XIP, heap under long streaming: the recipe's stages answer these.
- Not on the host: the speed dial on the headset route (silent clock, link loss mid-dial), a 44.1 kHz-only sink (SEID 1 fallback), bitpool-limited peers, page-scan variants, the player and
  UI integration beyond `tests/test_player_bt.c` (headset route, mono pass-through, starvation), wasm rendering of `UI_SCR_LIST`, TSan for scenario S, soak.
- Design items still open: patches B/C, `bt_ctrl_rnr_pending()`, AVRCP scrub, Home PLAY, idle disconnect,
  "BT" volume label, LRU of 2 headset bonds, REC → disconnect fallback (Exp 4h; a refused SUSPEND is
  now retried 3 times), the third round's deferred list above.
- The controller branch's H2 findings are still only in `docs/BT_CTRL_OPCODE_TABLE.md` §7 and
  `docs/BT_ROM_HCI_MAP.md` §6: fold them into the design's live log with this file.
