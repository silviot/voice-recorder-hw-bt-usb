# Documentation index

**New to embedded development?** [Make your first recording in the browser](FIRST_RECORDING.md), then follow the switch, audio samples and file through the code. For build commands, go to the [project quick start](../README.md#quick-start). Commands in the guides assume the repository root unless noted otherwise.

## Use the recorder

| Task | Guide |
| --- | --- |
| Replace stock firmware & set up the microSD card | **[First-time install & microSD setup guide](INSTALL.md)** (`backup`, header-last `flash --provision-sd`, directory map, and `restore-stock`) |
| Record, play and navigate | [OpenFW controls](../README.md#physical-controls--hardware-layout). The [factory manual](DEVICE_MANUAL.md) describes the original software and enclosure variants, **not** the replacement UI. |
| Organize audio and recover a bookmark | [microSD layout, library rules and resume](../open_fw/README.md#microsd-disk-layout-exfat); [offline card guides](../sdcard/) |
| Copy recordings or prepare media | [Host tools](../tools/README.md), including [audiobook, music and Cassini meeting import](../tools/README.md#importing-media-for-playback) |
| Implement a phone sync client | [+XREC v5 wire protocol](XREC_PROTOCOL.md) (OpenFW phone mode; legacy differences noted separately) |

## Develop and verify OpenFW

- [Engineering invariants](../AGENTS.md) and [firmware source map](../open_fw/README.md#directory-structure): start here before changing firmware or flash tooling.
- [Development workflow](DEVELOPMENT_WORKFLOW.md): host checks, image packaging, USB diagnostics and SRAM probes. The [CI workflow](../.github/workflows/ci.yml) lists the automated subset.
- [Emulators and UI renderer](EMULATOR_GUIDE.md): choose between browser interaction, native app scenarios, pixel checks and ARM QEMU.
- [HW_76 hardware reference](SL6801_HW76_HARDWARE.md): pinout, memory map, peripherals, reset and USB modes.
- [LVGL architecture](LVGL_ARCHITECTURE.md) and [display kit](UI_UX_DISPLAY_KIT.md): CPU1 rendering, EEZ screens, board porting, fonts, colors and controls.
- [Audio processing design](CLEAN_ROOM_AUDIO_PLAN.md): rationale for DSP profiles, voice activation and host ASR preparation.

## Bluetooth: implementation, evidence and design history

The default ARM build uses FreeRTOS and Bluedroid (`BT=1`); `BT=0` omits Bluetooth. For current behavior start with the [port source](../open_fw/bt_port/), [host harness](../open_fw/tests/bt_host/README.md) and [protocol](XREC_PROTOCOL.md). The documents below record different stages of development: an open milestone in a design or review is not necessarily a missing feature today.

| Question | Read |
| --- | --- |
| What was observed on a board? | [HW_76 session log](BT_HW_RESULTS.md), [sync throughput measurements](BT_SYNC_THROUGHPUT.md) and [individual measurement records](measurements/). Results apply to the build, peer and setup described. |
| Why two Bluetooth modes? | [Bluedroid integration plan](BLUETOOTH_BLUEDROID_PLAN.md) and [sync during recording design](BT_SYNC_SPEED_AND_RECORDING.md) |
| How did headphone playback come together? | [A2DP design](BT_A2DP_DESIGN.md), [audio core milestones](BT_A2DP_H0_H1.md), then [headphone session and UI implementation record](BT_A2DP_HP_SESSION.md) |
| Where did the controller contract come from? | [ROM interface](BT_ROM_INTERFACE.md), [HCI compatibility matrix](BT_HCI_MATRIX.md), [ROM message map](BT_ROM_HCI_MAP.md), [opcode policy](BT_CTRL_OPCODE_TABLE.md) and [Bluedroid driver contract](BT_HCI_DRIVER_CONTRACT.md). Static analysis and old source-line citations are not board traces. |
| Where are review decisions recorded? | [Review notes and triage](reviews/) |

## Stock firmware only

[Factory firmware analysis](FIRMWARE_ANALYSIS.md) documents `pen133_2.0.65` and the mask ROM. The [stock patch guide](../fw_mod/README.md) and [analysis tools](../tools/fw_analysis/README.md) are separate from the clean-room application. Stock binaries referenced there are local inputs, not downloads.
