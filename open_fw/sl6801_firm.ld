/*
 * Linker script for standalone open_fw Hybrid SRAM Bootstrap + SPI NOR XIP
 *
 * Flash layout (FIRM partition @ 0x00E000):
 *   0x00E000..0x00E02F : 48 B FIRM header (loadToRam=0x00804C00, loadLength=0x1000)
 *   0x00E030..0x00E42F : 1024 B Stage-1 pad
 *   0x00E430..0x00F42F : 4096 B .ram_boot copied by Stage-1 to SRAM 0x00804C00
 *   0x00F430+          : .text/.rodata + .data LMA, mapped by SPI NOR XIP to 0x00C0F430+
 *
 * SRAM 0x00800000..0x00804BFF (BootROM/RW-BT globals) and 0x00805C00..0x0081A37F
 * remain completely untouched. Stack starts at 0x0086AC08 descending.
 */
ENTRY(_start)

MEMORY
{
    /* LLD assigns OVERLAY members to the first compatible region. */
    EXP_ARENA (rwx) : ORIGIN = 0x00850000, LENGTH = 0x00008000
    RAM_BOOT  (rwx) : ORIGIN = 0x00804C00, LENGTH = 0x00001000
    XIP       (rx)  : ORIGIN = 0x00C0F430, LENGTH = 0x001ECBD0
    SRAM      (rwx) : ORIGIN = 0x0081A380, LENGTH = 0x00035C80
    EXP_OUT   (rw)  : ORIGIN = 0x00858000, LENGTH = 0x00004000
    SRAM_HI   (rwx) : ORIGIN = 0x0085C000, LENGTH = 0x0000B000
    /* Physical SRAM extends to 0x0087FFFF (stock FIRM used it for heaps). Unused by open_fw
     * unless built with OPENFW_RTOS=1; heap_5 region, NOT zeroed at boot. Verify on hardware. */
    RTOS_HEAP (rw)  : ORIGIN = 0x0086B000, LENGTH = 0x00015000
    /* RTOS builds only: stock-FIRM code/data area, unused by open_fw. Validated on silicon by Experiment 0
     * (2026-11-24: pattern intact after RW-BT ROM controller, DAC/mic DMA, SD, USB, CPU1 UI). heap_5 region 0. */
    RTOS_HEAP_LO (rw) : ORIGIN = 0x00805C00, LENGTH = 0x00014780
}

_estack = 0x0086AC08;

SECTIONS
{
    /* Stage-1 copies flash 0x00E430..0x00F42F (<= 4 KiB) to SRAM 0x00804C00 */
    .ram_boot 0x00804C00 : {
        KEEP(*(.text.entry))
        . = ALIGN(512);
        KEEP(*(.isr_vector))
        *(.ramtext .ramtext.*)
        . = ALIGN(4);
    } > RAM_BOOT

    ASSERT(SIZEOF(.ram_boot) <= 0x1000, ".ram_boot exceeds 4 KiB Stage-1 load window")

    /* Execute-in-Place code & read-only data mapped at 0x00C0F430 (flash 0x00F430) */
    .text 0x00C0F430 : {
        /* Only stream configuration calls these. Keep the per-frame SBC
         * encoder and the pacer's recovery path together in .bt_fast. */
        *libbluedroid.a:sbc_encoder.o(.text.SBC_Encoder_Init)
        *libbluedroid.a:sbc_analysis.o(.text.SbcAnalysisInit)
        *(EXCLUDE_FILE(
            *ui_spectrogram.o
            *lv_draw_sw_fill.o
            *lv_draw_sw_letter.o
            *lv_draw_sw_blend.o
            *lv_draw_sw_blend_to_rgb565.o
            *lv_draw_sw_border.o
            *lv_draw_sw_mask_rect.o
            *lv_font_fmt_txt.o
            *lv_tick.o
            *libbt_port.a:hp_sink.o
            *libbt_port.a:hp_tx.o
            *libbt_port.a:hp_sbc.o
            *libbt_port.a:hp_tx_bd.o
            *libbluedroid.a:sbc_analysis.o
            *libbluedroid.a:sbc_dct.o
            *libbluedroid.a:sbc_enc_bit_alloc_mono.o
            *libbluedroid.a:sbc_enc_bit_alloc_ste.o
            *libbluedroid.a:sbc_encoder.o
            *libbluedroid.a:sbc_packing.o
        ) .text .text.*)
        *(.cold.text .cold.text.*)
        *(EXCLUDE_FILE(*ui_spectrogram.o) .rodata .rodata.*)
        . = ALIGN(4);
        KEEP(*(.bt_link_roots))   /* BT=1 only: roots Bluedroid entry points against --gc-sections */
        . = ALIGN(4);
    } > XIP

    .data : ALIGN(128) {
        _sdata = .;
        KEEP(*(.data.cpu1_isr_vector))
        /* Hot LCD/LVGL/UI code & hot LUTs copied once at boot into zero-wait-state 96 MHz SRAM */
        *(.fast_ramtext .fast_ramtext.*)
        *ui_spectrogram.o(.text .text.*)
        *lv_draw_sw_fill.o(.text .text.*)
        *lv_draw_sw_letter.o(.text .text.*)
        *lv_draw_sw_blend.o(.text .text.*)
        *lv_draw_sw_blend_to_rgb565.o(.text .text.*)
        *lv_draw_sw_border.o(.text .text.*)
        *lv_draw_sw_mask_rect.o(.text .text.*)
        *lv_font_fmt_txt.o(.text .text.*)
        *lv_tick.o(.text .text.*)
        . = ALIGN(4);
        *(.fast_rodata .fast_rodata.*)
        *ui_spectrogram.o(.rodata .rodata.*)
        . = ALIGN(4);
        /* BT=1: Bluedroid/port/libc initialised data goes to .bt_data instead (main SRAM is nearly full) */
        *(EXCLUDE_FILE(*libbluedroid.a:* *libbt_port.a:* *libc.a:* *libclang_rt_min.a:*) .data .data.*)
        /* BENCH=1 only (empty otherwise): the few initialised bench knobs of libbt_port.a, kept out of .bt_data
         * (RTOS heap region, see the ratchet below); the zeroed bench statics go to .bt_lo_bss */
        *(.bench_data .bench_data.*)
        . = ALIGN(4);
        _edata = .;
    } > SRAM AT > XIP

    _sidata = LOADADDR(.data);

    .bss (NOLOAD) : ALIGN(4) {
        _sbss = .;
        *(EXCLUDE_FILE(*libbluedroid.a:* *libbt_port.a:* *libc.a:* *libclang_rt_min.a:* *bench_meas.o) .bss .bss.* COMMON)
        /* BT=1: the RW-BT ROM heap g_bt_heap (bt_port/bt_rom_bringup.c) stays here, where the legacy bt_hci.c had it */
        *libbt_port.a:bt_rom_bringup.o(.bss .bss.* COMMON)
        . = ALIGN(4);
        _ebss = .;
    } > SRAM

    /* Warm-reset persistent ring & crash breadcrumbs (not zeroed by reset_c_entry) */
    .noinit (NOLOAD) : ALIGN(4) {
        _snoinit = .;
        *(.noinit .noinit.*)
        . = ALIGN(4);
        _enoinit = .;
    } > SRAM

    ASSERT(_enoinit <= 0x00850000, ".data + .bss + .noinit overflowed into EXP_ARENA")

    .exp_arena 0x00850000 (NOLOAD) : ALIGN(4) {
        *(.exp_arena)
    } > EXP_ARENA

    /* The BTC tick and the browser need these tables independently of the
     * active file. Only the space after them can change on a codec switch. */
    .codec_tables : ALIGN(4) {
        _scodec_tables = .;
        *(.codec_tables)
        . = ALIGN(4);
        _ecodec_tables = .;
    } > EXP_ARENA AT > XIP
    _sicodec_tables = LOADADDR(.codec_tables);

    .exp_out 0x00858000 (NOLOAD) : ALIGN(4) {
        KEEP(*(.exp_out))
    } > EXP_OUT

    .bss_hi (NOLOAD) : ALIGN(4) {
        _sbss_hi = .;
        *(.bss_hi .bss_hi.*)
        . = ALIGN(4);
        _ebss_hi = .;
    } > SRAM_HI

    ASSERT(_ebss_hi <= 0x00867000, ".bss_hi overflowed into main stack")

    /* RTOS build only: kernel-owned static objects (idle/timer TCBs + stacks), then heap_5 takes the rest. */
    .rtos_static (NOLOAD) : ALIGN(8) {
        _srtos_static = .;
        *(.rtos_static .rtos_static.*)
        . = ALIGN(8);
        _ertos_static = .;
    } > RTOS_HEAP

    /* BT=1 only (empty otherwise): Bluedroid + port + picolibc static data, placed at the start of the RTOS
     * region (plan §4). .bt_data is loadable (LMA in XIP after .data) and copied by startup.c; .bt_bss is
     * zeroed by startup.c. The section order here is the VMA order inside RTOS_HEAP. */
    .bt_data : ALIGN(8) {
        _sbt_data = .;
        *libbluedroid.a:*(.data .data.*)
        *libbt_port.a:*(.data .data.*)
        *libc.a:*(.data .data.*)
        *libclang_rt_min.a:*(.data .data.*)
        . = ALIGN(4);
        _ebt_data = .;
    } > RTOS_HEAP AT > XIP

    _sibt_data = LOADADDR(.bt_data);

    .bt_bss (NOLOAD) : ALIGN(8) {
        _sbt_bss = .;
        *libbluedroid.a:*(.bss .bss.* COMMON)
        *libbt_port.a:*(.bss .bss.* COMMON)
        *libc.a:*(.bss .bss.* COMMON)
        *libclang_rt_min.a:*(.bss .bss.* COMMON)
        . = ALIGN(4);
        _ebt_bss = .;
    } > RTOS_HEAP

    /* BT=1 headphones (empty otherwise): the BTC tick's per-sample code (ring + resampler, SBC analysis / bit
     * allocation / packing) runs from zero-wait SRAM instead of XIP, where it shares the flash path with CPU1's UI and
     * every other task (silicon 2026-11-25: BTC took ~46 % of the CPU for 375 SBC frames/s from XIP). Placed at the
     * start of RTOS_HEAP_LO (the high region keeps its 32 KiB floor), copied by startup.c bt_static_init(). */
    .bt_fast : ALIGN(8) {
        _sbt_fast = .;
        *libbt_port.a:hp_sink.o(.text .text.*)
        *libbt_port.a:hp_tx.o(.text .text.*)
        *libbt_port.a:hp_sbc.o(.text .text.*)
        *libbt_port.a:hp_tx_bd.o(.text .text.*)
        *libbluedroid.a:sbc_analysis.o(.text .text.*)
        *libbluedroid.a:sbc_dct.o(.text .text.*)
        *libbluedroid.a:sbc_enc_bit_alloc_mono.o(.text .text.*)
        *libbluedroid.a:sbc_enc_bit_alloc_ste.o(.text .text.*)
        *libbluedroid.a:sbc_encoder.o(.text .text.*)
        *libbluedroid.a:sbc_packing.o(.text .text.*)
        *(.bt_fast.text .bt_fast.text.*)   /* BT_FAST (bt_rom_if.h): bt_ctrl / ROM-glue hot path */
        . = ALIGN(8);
        _ebt_fast = .;
    } > RTOS_HEAP_LO AT > XIP

    _sibt_fast = LOADADDR(.bt_fast);

    /* CPU1 fault handlers and live UI sync helpers (OPENFW_UI_FASTFUNC, <1 KiB) placed in zero-wait SRAM
     * (RTOS_HEAP_LO) and copied at boot by ui_fast_static_init(). Keep small so RTOS_HEAP_LO stays >= ~55 KiB. */
    .ui_fast : ALIGN(8) {
        _sui_fast = .;
        *(.ui_fast.text .ui_fast.text.*)
        . = ALIGN(8);
        _eui_fast = .;
    } > RTOS_HEAP_LO AT > XIP

    _siui_fast = LOADADDR(.ui_fast);

    /* Diagnostic BENCH=1 / HCI_PROBE=1 static buffers (empty in release BT=1 / BT=0): keep .bss and .bss_hi
     * within their bounds. The bench image runs the BT tests, so it must pass the same heap ratchet and 76 KiB
     * total as the release image (ASSERTs below): bench-only statics of libbt_port.a go here, never to its default
     * .bss (.bt_bss), and their sum is bounded by heap_lo (BT=1 BENCH=1 at 4 KiB bt_bench_fw.c capture: 11.4 KiB
     * here, heap_lo 44816 B, 520 B above the total floor). */
    .bt_lo_bss (NOLOAD) : ALIGN(8) {
        _sbt_lo_bss = .;
        *bench_meas.o(.bss .bss.* COMMON)
        *(.bt_lo_bss .bt_lo_bss.*)
        . = ALIGN(8);
        _ebt_lo_bss = .;
    } > RTOS_HEAP_LO

    .rtos_heap_lo (NOLOAD) : ALIGN(8) {
        _srtos_heap_lo = .;
        . = ORIGIN(RTOS_HEAP_LO) + LENGTH(RTOS_HEAP_LO);
        _ertos_heap_lo = .;
    } > RTOS_HEAP_LO

    ASSERT(_srtos_heap_lo >= 0x00805C00 && _ertos_heap_lo <= 0x0081A380, "RTOS_HEAP_LO outside the validated range")
    ASSERT(_srtos_heap_lo >= _ebt_lo_bss && _sbt_lo_bss >= _eui_fast && _sui_fast >= _ebt_fast, "RTOS_HEAP_LO static sections overlap")

    .rtos_heap (NOLOAD) : ALIGN(8) {
        _srtos_heap0 = .;
        . = ORIGIN(RTOS_HEAP) + LENGTH(RTOS_HEAP);
        _ertos_heap0 = .;
    } > RTOS_HEAP

    ASSERT(_ertos_heap0 == ORIGIN(RTOS_HEAP) + LENGTH(RTOS_HEAP), ".rtos_heap must end at the RTOS_HEAP region end")
    ASSERT(_srtos_heap0 >= _ertos_static, ".rtos_heap overlaps .rtos_static")
    ASSERT(_srtos_heap0 >= _ebt_bss, ".rtos_heap overlaps .bt_bss")
    ASSERT(_sbt_bss >= _ebt_data && _sbt_data >= _ertos_static, "RTOS_HEAP static sections overlap")
    ASSERT(_ertos_heap0 - _srtos_heap0 >= 0x8000, "heap_5 region below 32 KiB after BT static data")
    /* Ratchet, not a floor: the high heap_5 region measured on the release BT=1 image (33528 B at 7a82e54 + fix).
     * Bluedroid ran out of heap in the field, so a new static in libbt_port.a / libbluedroid.a / libc.a must not
     * land in .bt_bss silently (one byte there costs 8 B of heap through the ALIGN(8) below .rtos_heap). Put
     * port statics in .bss_hi (bt_xrec_fw.c BT_HI_STATIC, bt_hp_bluedroid.c HP_HI) instead; lower this value only
     * deliberately, with the reason in the commit (docs/DEVELOPMENT_WORKFLOW.md "Memory Budget Checks"). */
    ASSERT(_ertos_heap0 - _srtos_heap0 >= 33528, "heap_5 high region shrank: a new static in .bt_bss? see the ratchet note")
    ASSERT((_ertos_heap_lo - _srtos_heap_lo) + (_ertos_heap0 - _srtos_heap0) >= 0x13000, "total heap_5 below 76 KiB (Bluedroid + tasks need headroom)")

    /* Last loadable bytes in XIP. Each decoder has a distinct flash image
     * and runs at the same SRAM address. DEV_EXP reserves the whole arena
     * and has no tables or overlays. Keep the two flash copies word aligned. */
    OVERLAY _ecodec_tables : AT(LOADADDR(.ui_fast) + SIZEOF(.ui_fast)) {
        .mp3_fast { *(.mp3_fast.text .mp3_fast.rodata) }
        .aac_fast { *(.aac_fast.text .aac_fast.rodata) }
    }
    _scodec = _ecodec_tables;
    _simp3_fast = LOADADDR(.mp3_fast);
    _siaac_fast = LOADADDR(.aac_fast);
    _emp3_fast = _scodec + SIZEOF(.mp3_fast);
    _eaac_fast = _scodec + SIZEOF(.aac_fast);
    ASSERT(ADDR(.mp3_fast) == _scodec && ADDR(.aac_fast) == _scodec, "decoder overlay address mismatch")
    ASSERT((_scodec | _simp3_fast | _siaac_fast) % 4 == 0, "unaligned decoder address")
    ASSERT((SIZEOF(.mp3_fast) % 4) == 0 && (SIZEOF(.aac_fast) % 4) == 0, "unaligned decoder copy")
    ASSERT(MAX(_emp3_fast, _eaac_fast) <= ORIGIN(EXP_ARENA) + LENGTH(EXP_ARENA), "decoder overflows EXP_ARENA")
    ASSERT(_siaac_fast + SIZEOF(.aac_fast) <= ORIGIN(XIP) + LENGTH(XIP), "decoder overflows XIP")

    /DISCARD/ : {
        *(.ARM.exidx* .ARM.extab* .comment .note*)
    }
}
