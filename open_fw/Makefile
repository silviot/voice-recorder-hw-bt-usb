# Build system for Cassini OpenFW (standalone clean-room SL6801 firmware)
#
# Usage:
#   make -C open_fw            # Compile & pack standalone open_fw FIRM partition (= `all`; BT=1: Bluedroid, needs picolibc)
#   make -C open_fw BT=0       # The same without Bluetooth (no picolibc / meson / ninja needed)
#   make -C open_fw test-host  # Compile & run host unit tests (crypto, wav, exfat, LVGL UI)
#   make -C open_fw update-up  # Also build 2 MB flash image + 0:\update.up (requires ../dumps/firmware_2M.bin)
#   make -C open_fw clean      # Remove build artifacts
#
# SPDX-License-Identifier: MIT

# `all` must be the default goal: the picolibc rule (bt/firmware.mk) and $(CONFIG_STAMP) appear before it, and make
# would otherwise pick whichever comes first (a goal-less `make` then only wrote .config or checked libc.a).
.DEFAULT_GOAL := all

CLANG    ?= clang
HOST_CC  ?= cc
LLD      ?= $(shell which ld.lld 2>/dev/null || find /usr/lib "$${ANDROID_HOME:-$$HOME/Android/Sdk}/ndk" -maxdepth 8 \( -type f -o -type l \) -executable -name ld.lld 2>/dev/null | head -n 1)
WASM_LD  ?= $(shell which wasm-ld 2>/dev/null || find /usr/lib "$${ANDROID_HOME:-$$HOME/Android/Sdk}/ndk" -maxdepth 8 \( -type f -o -type l \) -executable -name wasm-ld 2>/dev/null | head -n 1)
OBJCOPY  ?= $(shell which llvm-objcopy 2>/dev/null || find /usr/lib "$${ANDROID_HOME:-$$HOME/Android/Sdk}/ndk" -maxdepth 8 \( -type f -o -type l \) -executable -name llvm-objcopy 2>/dev/null | head -n 1)
AR       ?= $(shell which llvm-ar 2>/dev/null || which ar 2>/dev/null)

LVGL_DIR := third_party/lvgl
LVGL_TAG := v9.2.2

ifeq ($(DEV_EXP),1)
BUILD_DIR ?= /tmp/sl6801_openfw_devexp
else
BUILD_DIR ?= /tmp/sl6801_openfw
endif

# BT=1 (default since plan step 9, parity reached): Bluedroid host stack (docs/BLUETOOTH_BLUEDROID_PLAN.md); implies
# RTOS=1 and builds picolibc once (tools/build_picolibc.sh: meson + ninja). BT=0: the supported image without Bluetooth.
BT ?= 1
ifeq ($(BT),1)
override RTOS := 1
endif
# RTOS=1: run the app as a FreeRTOS task (prerequisite for Bluedroid; forced by BT=1). BT=0 images default to 0.
RTOS ?= 0
RTOS_SELFTEST ?= 0
FREERTOS_DIR := third_party/freertos
ifeq ($(RTOS),1)
RTOS_INC   := -Isrc/rtos -Isrc/rtos/shim -I$(FREERTOS_DIR)/include -I$(FREERTOS_DIR)/portable/GCC/ARM_CM4F
RTOS_DEFS  := -DOPENFW_RTOS=1 -DOPENFW_RTOS_SELFTEST=$(RTOS_SELFTEST) -DOPENFW_BT_BLUEDROID=$(BT)
else
RTOS_INC   :=
RTOS_DEFS  := -DOPENFW_RTOS=0
endif

LVGL_INC := -I$(LVGL_DIR) -DLV_CONF_INCLUDE_SIMPLE=1

CFLAGS   := --target=thumbv7em-none-eabi -mcpu=cortex-m4 -mfpu=fpv4-sp-d16 -mfloat-abi=hard -mthumb \
            -Os -Wall -Wextra -Werror -MMD -MP -ffreestanding -fno-builtin -fno-stack-protector \
            -ffunction-sections -fdata-sections \
            -Iinclude -Isrc/ui -Isrc/ui/eez $(LVGL_INC) $(RTOS_INC) $(RTOS_DEFS) -I$(BUILD_DIR)
ifeq ($(DEV_EXP),1)
CFLAGS   += -DOPENFW_ENABLE_USB_EXP=1 -DOPENFW_UNATTENDED_DEV=1
else ifeq ($(UNATTENDED_DEV),1)
CFLAGS   += -DOPENFW_UNATTENDED_DEV=1
endif
# HCI_PROBE=1 (requires BT=1): Exp 1 stage A/B probe image (plan M5; bt_port/hci_probe.c, docs/BT_HW_RESULTS.md).
# Diagnostic only: no phone or headphones mode (the Bluetooth tile shows a toast).
HCI_PROBE ?= 0
ifeq ($(HCI_PROBE),1)
ifneq ($(BT),1)
$(error HCI_PROBE=1 requires BT=1)
endif
CFLAGS   += -DOPENFW_HCI_PROBE=1
endif
# BENCH=1 (BT=1 phone images only): the bench image for unattended silicon tests (docs/BT_HW_RESULTS.md "Phone mode
# (BT=1) on silicon"): the one-shot SD:/BTBENCH.RUN trigger and its overrides (SSP autoconfirm, fixed XREC PIN). A
# release BT=1 image has neither, so card or USB-disk access alone cannot arm an unattended pairing (review finding).
BENCH ?= 0
ifeq ($(BENCH),1)
ifneq ($(BT)$(HCI_PROBE),10)
$(error BENCH=1 requires BT=1 without HCI_PROBE=1)
endif
CFLAGS   += -DOPENFW_BT_BENCH_IMAGE=1
endif
# PROFILE_REC=1 adds CPU0 timing windows to the recording bench.
ifeq ($(PROFILE_REC),1)
ifneq ($(BENCH),1)
$(error PROFILE_REC=1 requires BENCH=1)
endif
CFLAGS += -DOPENFW_PROFILE_REC=1
endif
# HP_GATES=1 (with BENCH=1): bench HCI trace in bt_ctrl. The headphones rows 0401 0402 0405 0408 are forwarded in
# every BT=1 image (bt/Makefile.bluedroid).
ifeq ($(HP_GATES),1)
ifneq ($(BENCH),1)
$(error HP_GATES=1 requires BENCH=1)
endif
endif
# KEYTEST_MISMATCH=1 (with BENCH=1; plan step 6b): stage the session private key with the PUBLIC key of a second,
# unrelated key pair. If the ROM really uses the staged pair, SSP pairing must fail (DHKey check); if it silently
# keeps its fixed key, pairing succeeds. Test image only: it can never pair.
KEYTEST_MISMATCH ?= 0
ifeq ($(KEYTEST_MISMATCH),1)
ifneq ($(BENCH),1)
$(error KEYTEST_MISMATCH=1 requires BENCH=1)
endif
CFLAGS   += -DOPENFW_BT_KEYTEST_MISMATCH=1
endif

LVGL_CFLAGS := --target=thumbv7em-none-eabi -mcpu=cortex-m4 -mfpu=fpv4-sp-d16 -mfloat-abi=hard -mthumb \
               -O2 -fno-jump-tables -ffreestanding -fno-builtin -fno-stack-protector \
               -ffunction-sections -fdata-sections \
               -Wno-unused-parameter -Wno-sign-compare \
               -Iinclude $(LVGL_INC)

HOST_CFLAGS := -O2 -Wall -Wextra -Werror -Iinclude -Isrc/ui -Isrc/ui/eez $(LVGL_INC)
LVGL_HOST_CFLAGS := -O2 -Wno-unused-parameter -Wno-sign-compare -Iinclude $(LVGL_INC)

# Minimal LVGL v9.2 source set (core, display, SW draw, flex, built-in stdlib, enabled widgets)
LVGL_SRCS := \
	$(LVGL_DIR)/src/lv_init.c \
	$(wildcard $(LVGL_DIR)/src/core/*.c) \
	$(wildcard $(LVGL_DIR)/src/display/*.c) \
	$(wildcard $(LVGL_DIR)/src/draw/*.c) \
	$(wildcard $(LVGL_DIR)/src/draw/sw/*.c) \
	$(wildcard $(LVGL_DIR)/src/draw/sw/blend/*.c) \
	$(LVGL_DIR)/src/font/lv_font.c \
	$(LVGL_DIR)/src/font/lv_font_fmt_txt.c \
	$(wildcard $(LVGL_DIR)/src/indev/*.c) \
	$(wildcard $(LVGL_DIR)/src/layouts/*.c) \
	$(wildcard $(LVGL_DIR)/src/layouts/flex/*.c) \
	$(wildcard $(LVGL_DIR)/src/libs/bin_decoder/*.c) \
	$(wildcard $(LVGL_DIR)/src/misc/*.c) \
	$(wildcard $(LVGL_DIR)/src/misc/cache/*.c) \
	$(wildcard $(LVGL_DIR)/src/osal/*.c) \
	$(wildcard $(LVGL_DIR)/src/stdlib/*.c) \
	$(wildcard $(LVGL_DIR)/src/stdlib/builtin/*.c) \
	$(wildcard $(LVGL_DIR)/src/tick/*.c) \
	$(wildcard $(LVGL_DIR)/src/themes/*.c) \
	$(wildcard $(LVGL_DIR)/src/widgets/bar/*.c) \
	$(wildcard $(LVGL_DIR)/src/widgets/image/*.c) \
	$(wildcard $(LVGL_DIR)/src/widgets/label/*.c)

LVGL_OBJS      := $(patsubst $(LVGL_DIR)/%.c,$(BUILD_DIR)/lvgl_arm/%.o,$(LVGL_SRCS))
LVGL_HOST_OBJS := $(patsubst $(LVGL_DIR)/%.c,$(BUILD_DIR)/lvgl_host/%.o,$(LVGL_SRCS))

EEZ_SRCS  := src/ui/eez/ui.c src/ui/eez/screens.c src/ui/eez/styles.c src/ui/eez/images.c

# CORE_SRCS: every image (and, minus startup.c, the WASM build, which is pinned to the no-BT configuration). The
# Bluetooth phone/headphones modes are bt_port/ (bt/firmware.mk, BT=1); xrec_proto.c is their XREC protocol.
CORE_SRCS := src/startup.c src/wdt_timer.c src/rtc.c src/uart.c src/pmu.c \
             src/keys.c src/lcd_st7735s.c src/cpu1_ui.c src/ui_spectrogram.c \
             src/ui/ui_port.c src/ui/ui_theme.c src/ui/ui_fonts.c src/ui/ui_i18n.c src/ui/ui_screens.c \
             $(EEZ_SRCS) \
             src/sdio.c src/audio_dma.c src/audio_dac.c src/audio_dsp.c \
             src/usb_scsi.c src/usb_musb.c src/bt_rf.c \
             src/xrec_proto.c src/xrec_z.c src/recorder.c src/player.c \
             src/exp_runner.c src/crypto.c src/wav.c src/cwx.c src/exfat.c \
             src/persist.c src/apmem.c src/hsprobe_log.c src/hsprobe.c src/main.c
SRCS      := $(CORE_SRCS)
ifeq ($(BT),1)
SRCS      += src/audio_out.c   # output dispatch DAC / headset / both (include/audio_out.h; BT=0 aliases the DAC)
SRCS      += src/ui/ui_i18n_bt.c   # BT UI strings, 18 languages (include/openfw_i18n_bt.h; not in the BT=0 image)
endif
ifeq ($(BENCH),1)
SRCS      += src/bench_meas.c      # F0 measurement counters (include/openfw_bench_meas.h): bench images only
endif
OBJS      := $(patsubst src/%.c,$(BUILD_DIR)/%.o,$(SRCS))
$(BUILD_DIR)/audio_out.o: CFLAGS += -Ibt_port
$(BUILD_DIR)/ui/ui_screens.o: CFLAGS += -fno-jump-tables

# FreeRTOS kernel + glue (ARM link only; not part of WASM/host builds)
RTOS_SRCS := $(FREERTOS_DIR)/tasks.c $(FREERTOS_DIR)/queue.c $(FREERTOS_DIR)/list.c \
             $(FREERTOS_DIR)/timers.c $(FREERTOS_DIR)/event_groups.c $(FREERTOS_DIR)/stream_buffer.c \
             $(FREERTOS_DIR)/portable/GCC/ARM_CM4F/port.c $(FREERTOS_DIR)/portable/MemMang/heap_5.c \
             src/rtos/rtos_port.c
ifneq ($(BT),1)
RTOS_SRCS += src/rtos/libc_min.c   # BT=1 links picolibc instead
endif
RTOS_OBJS := $(patsubst %.c,$(BUILD_DIR)/rtos/%.o,$(RTOS_SRCS))
ifeq ($(RTOS_SELFTEST),1)
RTOS_OBJS += $(BUILD_DIR)/rtos/src/rtos/rtos_selftest.o
endif
ifeq ($(RTOS),1)
ARM_OBJS  := $(OBJS) $(RTOS_OBJS)
else
ARM_OBJS  := $(OBJS)
endif

include bt/firmware.mk

SPLASH_PNG  := ../assets/cassini_welcome_80x40.png
SPLASH_HDR  := $(BUILD_DIR)/cassini_splash.h
STOCK_DUMP  := ../dumps/firmware_2M.bin
OUT_BIN     := ../dumps/firmware_2M_openfw.bin
OUT_UP      := ../dumps/update_openfw.up
# QEMU-only probe images (HCI_PROBE_AUTORUN runs the probe on every boot; HCI_PROBE_WAIVE_LIVENESS waives its checks)
# never go to ../dumps, whose 2 MB image is what tools/dev_cycle.py flash writes (docs/BT_HW_RESULTS.md).
HCI_PROBE_QEMU_ONLY := $(filter-out 0,$(HCI_PROBE_AUTORUN) $(HCI_PROBE_WAIVE_LIVENESS))

.PHONY: all test-host test-host-san ui-gallery test-qemu test-qemu-rtos test-qemu-bt test-qemu-hciprobe test-qemu-hciprobe-full qemu-stub update-up wasm clean force-config fetch-lvgl

CONFIG_STAMP := $(BUILD_DIR)/.config

$(CONFIG_STAMP): force-config | $(BUILD_DIR)
	@printf '%s\n' '$(CFLAGS)' > $@.tmp
	@if cmp -s $@.tmp $@ 2>/dev/null; then rm -f $@.tmp; else mv $@.tmp $@; fi

fetch-lvgl: $(LVGL_DIR)/lvgl.h

$(LVGL_DIR)/lvgl.h:
	@mkdir -p $(dir $(LVGL_DIR))
	git clone --depth 1 --branch $(LVGL_TAG) https://github.com/lvgl/lvgl.git $(LVGL_DIR)
	@rm -rf $(LVGL_DIR)/.git

all: $(LVGL_DIR)/lvgl.h $(BUILD_DIR)/open_fw_firm.bin

$(BUILD_DIR):
	@mkdir -p $(BUILD_DIR)

$(SPLASH_HDR): $(SPLASH_PNG) tools/png_to_rgb565_h.py | $(BUILD_DIR)
	python3 tools/png_to_rgb565_h.py $(SPLASH_PNG) --out $@

LVGL_DATA_FAST_SRCS := \
	lv_tlsf.c lv_timer.c lv_style.c lv_draw_label.c lv_font.c lv_draw_sw_gradient.c \
	lv_os_none.c lv_os.c lv_palette.c lv_utils.c \
	lv_group.c lv_obj.c lv_obj_class.c lv_obj_draw.c lv_obj_event.c lv_obj_pos.c \
	lv_obj_scroll.c lv_obj_style.c lv_obj_style_gen.c lv_display.c lv_draw_buf.c \
	lv_draw_image.c lv_draw_rect.c lv_image_decoder.c lv_draw_sw_img.c lv_draw_sw_transform.c \
	lv_indev.c lv_bin_decoder.c lv_cache.c lv_cache_entry.c lv_cache_lru_rb.c \
	lv_image_cache.c lv_image_header_cache.c lv_anim.c lv_area.c lv_color.c lv_event.c \
	lv_fs.c lv_ll.c lv_rb.c lv_string_builtin.c lv_bar.c lv_image.c lv_label.c \
	lv_draw_sw.c lv_text.c lv_color_op.c
LVGL_DATA_FAST_FNS  := \
	lv_tlsf_block_size lv_tlsf_malloc block_locate_free block_prepare_used \
	lv_tlsf_free block_merge_next lv_tlsf_realloc block_mark_as_used block_split block_remove \
	block_insert remove_free_block block_mark_as_free block_absorb \
	lv_timer_handler lv_timer_resume lv_timer_ready lv_timer_pause \
	lv_style_init lv_style_remove_prop lv_style_set_prop lv_style_get_prop \
	lv_style_prop_get_default lv_style_is_empty lv_style_prop_lookup_flags \
	lv_draw_label lv_draw_label_dsc_init lv_draw_label_iterate_characters lv_draw_task_get_label_dsc \
	lv_font_get_glyph_bitmap lv_font_glyph_release_draw_data lv_font_get_glyph_dsc \
	lv_font_get_glyph_width lv_font_get_line_height \
	lv_gradient_get lv_gradient_color_calculate lv_gradient_cleanup \
	lv_mutex_lock lv_mutex_unlock lv_lock lv_unlock lv_palette_main \
	lv_utils_bsearch \
	lv_group_get_editing \
	lv_obj_add_state lv_obj_event update_obj_state lv_obj_is_editable \
	lv_obj_init_draw_image_dsc \
	lv_event_get_indev lv_event_get_key lv_event_get_layer lv_event_set_ext_draw_size \
	lv_obj_get_click_area lv_obj_refresh_self_size lv_obj_set_width lv_obj_set_x \
	lv_obj_get_scroll_dir lv_obj_get_scroll_top lv_obj_get_scrollbar_mode \
	lv_obj_scroll_by_bounded lv_obj_scroll_to_view_recursive lv_obj_scroll_to_x lv_obj_scroll_to_y \
	scroll_area_into_view scroll_end_cb \
	get_trans_style lv_obj_calculate_style_text_align lv_obj_style_create_transition lv_obj_style_state_compare \
	lv_obj_set_style_width lv_obj_set_style_x \
	lv_display_enable_invalidation lv_display_get_color_format \
	lv_draw_buf_init _calculate_draw_buf_size \
	lv_draw_buf_adjust_stride lv_draw_buf_dup_ex lv_draw_buf_flush_cache \
	lv_draw_buf_from_image lv_draw_buf_has_flag lv_draw_buf_premultiply \
	img_decode_and_draw lv_draw_image lv_draw_image_normal_helper lv_draw_image_tiled_helper \
	lv_draw_rect_dsc_init \
	image_decoder_get_info lv_image_decoder_add_to_cache lv_image_decoder_close \
	lv_image_decoder_get_area lv_image_decoder_get_info lv_image_decoder_open lv_image_decoder_post_process \
	img_draw_core lv_draw_sw_image lv_draw_sw_transform transform_point_upscaled \
	get_indev indev_reset_core lv_indev_reset lv_indev_send_event \
	decode_alpha_only decode_indexed free_decoder_data fs_read_file_at get_decoder_data \
	lv_bin_decoder_close lv_bin_decoder_get_area lv_bin_decoder_info lv_bin_decoder_open \
	cache_add_internal_no_lock cache_evict_one_internal_no_lock \
	lv_cache_acquire lv_cache_add lv_cache_is_enabled lv_cache_release \
	lv_cache_entry_acquire_data lv_cache_entry_delete lv_cache_entry_get_data lv_cache_entry_get_entry \
	lv_cache_entry_get_ref lv_cache_entry_get_size lv_cache_entry_init lv_cache_entry_is_invalid lv_cache_entry_release_data \
	add_cb alloc_cb cnt_get_data_size_cb destroy_cb drop_all_cb drop_cb get_cb get_victim_cb \
	init_cnt_cb init_size_cb remove_cb reserve_cond_cb size_get_data_size_cb \
	image_cache_compare_cb image_cache_free_cb lv_image_cache_is_enabled \
	image_header_cache_compare_cb image_header_cache_free_cb lv_image_header_cache_is_enabled \
	lv_anim_get anim_mark_list_change remove_anim lv_anim_set_completed_cb lv_anim_set_delay lv_anim_set_early_apply \
	lv_anim_set_playback_delay lv_anim_set_playback_duration lv_anim_set_repeat_count \
	lv_anim_set_repeat_delay lv_anim_set_start_cb lv_anim_set_user_data \
	lv_area_set_height lv_area_set_width lv_pct_to_px \
	lv_color16_premultiply lv_color_premultiply lv_color_white \
	lv_event_get_code lv_event_get_current_target lv_event_get_param lv_event_get_target \
	lv_fs_close lv_fs_get_drv lv_fs_get_ext lv_fs_open lv_fs_read lv_fs_seek \
	lv_ll_init lv_ll_move_before lv_ll_clear_custom \
	lv_rb_destroy lv_rb_drop_node lv_rb_find lv_rb_init lv_rb_insert lv_rb_remove_node rb_delete_color \
	lv_memmove lv_strcmp lv_strlen \
	lv_bar_anim lv_bar_anim_completed lv_bar_event \
	lv_image_event lv_image_get_pivot lv_image_set_pivot lv_image_set_rotation lv_image_set_src scale_update update_align \
	lv_label_event lv_label_get_letter_on lv_label_refr_text lv_label_set_dot_tmp \
	lv_label_revert_dots get_label_flags calculate_x_coordinate lv_label_dot_tmp_free \
	lv_anim_path_cubic_bezier rb_left_rotate rb_right_rotate disp_event_cb \
	scroll_y_anim set_ofs_x_anim set_ofs_y_anim \
	trans_anim_cb trans_anim_start_cb trans_anim_completed_cb \
	lv_color_mix lv_obj_remove_style style_has_flag full_cache_refresh lv_style_reset \
	lv_text_utf8_size lv_text_utf8_prev lv_text_utf8_get_byte_id \
	lv_text_utf8_get_char_id lv_text_utf8_get_length lv_draw_sw_layer

LVGL_FAST_RODATA_SRCS := lv_math.c lv_style.c lv_palette.c lv_text.c lv_obj.c lv_bar.c lv_image.c lv_label.c lv_cache_lru_rb.c
LVGL_FAST_RODATA := \
	sin0_90_table lv_style_builtin_prop_flag_lookup_table lv_palette_main.colors \
	lv_text_encoded_size lv_text_encoded_conv_wc lv_text_encoded_next lv_text_encoded_prev \
	lv_text_encoded_get_byte_id lv_text_encoded_get_char_id lv_text_get_encoded_length \
	lv_obj_class lv_bar_class lv_image_class lv_label_class \
	lv_cache_class_lru_rb_count lv_cache_class_lru_rb_size

LVGL_UI_FAST_SRCS := lv_obj.c lv_obj_pos.c lv_obj_scroll.c lv_obj_style.c lv_obj_tree.c lv_obj_draw.c lv_obj_event.c lv_display.c lv_event.c lv_indev.c lv_group.c lv_layout.c lv_math.c lv_draw_image.c lv_draw_mask.c lv_draw_sw_mask.c lv_draw_sw.c lv_array.c lv_string_builtin.c lv_mem.c lv_mem_core_builtin.c lv_text.c lv_refr.c lv_draw.c lv_draw_rect.c lv_draw_buf.c lv_area.c lv_anim.c lv_color.c lv_obj_style_gen.c lv_ll.c
LVGL_UI_FAST_FNS  := \
	dispatch evaluate \
	lv_obj_has_flag lv_obj_has_flag_any lv_obj_get_state lv_obj_get_ext_draw_size \
	lv_obj_refresh_ext_draw_size lv_obj_calculate_ext_draw_size lv_obj_get_layer_type \
	lv_obj_send_event lv_obj_event_base \
	lv_obj_init_draw_rect_dsc lv_obj_init_draw_label_dsc \
	lv_obj_invalidate lv_obj_invalidate_area lv_obj_area_is_visible \
	lv_obj_get_coords lv_obj_get_content_coords lv_obj_mark_layout_as_dirty \
	lv_obj_is_layout_positioned lv_obj_update_layout layout_update_core lv_obj_get_transformed_area \
	lv_obj_get_style_space_left lv_obj_get_style_space_right \
	lv_obj_get_style_space_top lv_obj_get_style_space_bottom transform_point_array \
	lv_obj_get_style_prop get_selector_style_prop get_prop_core lv_obj_set_local_style_prop \
	lv_obj_get_local_style_prop lv_obj_style_apply_color_filter \
	lv_obj_refresh_style lv_obj_update_layer_type refresh_children_style \
	lv_obj_get_style_opa_recursive lv_obj_get_style_opa_layered lv_obj_get_style_bitmap_mask_src \
	lv_obj_get_style_blend_mode trans_delete \
	lv_obj_add_flag lv_obj_remove_flag lv_obj_allocate_spec_attr \
	lv_obj_refr_size lv_obj_refr_pos lv_obj_move_to lv_obj_move_children_by \
	lv_obj_transform_point_array lv_obj_get_width lv_obj_get_height \
	lv_obj_get_self_width lv_obj_get_self_height lv_obj_set_y \
	lv_obj_get_content_width lv_clamp_width lv_obj_get_content_height lv_clamp_height \
	lv_obj_get_scrollbar_area lv_obj_scroll_by lv_obj_scroll_by_raw lv_obj_get_scroll_left \
	lv_obj_get_scroll_right lv_obj_get_scroll_bottom lv_obj_readjust_scroll \
	lv_obj_scrollbar_invalidate lv_obj_get_scroll_x lv_obj_get_scroll_y scroll_x_anim \
	lv_obj_get_display lv_obj_get_screen lv_obj_get_parent lv_obj_get_child_count lv_obj_get_child \
	lv_group_get_focused lv_group_focus_next focus_next_core \
	lv_display_is_invalidation_enabled lv_display_send_event lv_display_get_next lv_display_get_default \
	lv_display_is_double_buffered lv_display_get_horizontal_resolution lv_display_get_vertical_resolution \
	lv_display_get_screen_active lv_display_get_screen_prev \
	lv_display_get_layer_bottom lv_display_get_layer_top lv_display_get_layer_sys \
	lv_display_get_dpi lv_display_flush_ready lv_display_flush_is_last wait_for_flushing \
	lv_event_send lv_event_push lv_event_pop \
	lv_indev_active lv_indev_get_next lv_indev_get_type lv_indev_get_group \
	lv_indev_get_scroll_dir lv_indev_get_scroll_obj \
	lv_layout_apply lv_trigo_sin lv_map lv_cubic_bezier \
	lv_draw_layer lv_draw_image_dsc_init lv_image_src_get_type lv_image_buf_get_transformed_area \
	lv_draw_mask_rect_dsc_init lv_draw_mask_rect lv_draw_sw_mask_cleanup \
	lv_draw_sw_mask_apply lv_draw_sw_mask_free_param lv_draw_sw_mask_radius_init lv_draw_mask_radius \
	lv_array_front lv_array_size lv_memcpy lv_memset lv_strdup \
	lv_malloc lv_malloc_zeroed lv_realloc lv_free lv_malloc_core lv_free_core lv_realloc_core \
	lv_text_get_size lv_text_get_next_line lv_text_get_width lv_text_encoded_letter_next_2 lv_text_utf8_next \
	lv_refr_now lv_display_refr_timer lv_obj_redraw refr_obj lv_inv_area \
	lv_refr_get_disp_refreshing refr_area_part lv_refr_get_top_obj refr_obj_and_children \
	lv_draw_add_task lv_draw_finalize_task_creation lv_draw_dispatch lv_draw_dispatch_layer \
	lv_draw_dispatch_request lv_draw_dispatch_wait_for_request lv_draw_get_next_available_task \
	lv_draw_layer_create lv_draw_layer_alloc_buf lv_draw_layer_go_to_xy layer_reshape_draw_buf \
	lv_draw_fill_dsc_init lv_draw_border_dsc_init lv_draw_rect \
	lv_draw_buf_clear lv_draw_buf_goto_xy lv_draw_buf_copy \
	lv_draw_buf_width_to_stride width_to_stride \
	lv_draw_buf_create lv_draw_buf_create_ex lv_draw_buf_reshape lv_draw_buf_destroy \
	buf_malloc buf_free buf_align \
	lv_area_set lv_area_get_width lv_area_get_height \
	lv_area_get_size lv_area_increase lv_area_move lv_area_intersect lv_area_diff \
	lv_area_is_on lv_area_is_in lv_area_join lv_area_is_point_on lv_point_set lv_area_is_out \
	lv_area_align lv_point_transform lv_point_array_transform \
	anim_timer lv_anim_init lv_anim_path_linear lv_anim_start resolve_time remove_concurrent_anims \
	lv_anim_delete lv_anim_count_running lv_anim_speed_clamped lv_anim_refr_now \
	lv_anim_path_ease_out lv_anim_path_ease_in_out lv_anim_set_var lv_anim_set_exec_cb \
	lv_anim_set_duration lv_anim_set_values lv_anim_set_path_cb lv_anim_set_deleted_cb \
	lv_color_format_get_bpp lv_color_format_has_alpha lv_color_to_u16 lv_color_black \
	lv_color_make lv_color_format_get_size lv_color_eq lv_color_hex lv_color_16_16_mix \
	lv_obj_set_style_bg_color lv_obj_set_style_y \
	lv_ll_ins_head lv_ll_ins_prev lv_ll_get_head lv_ll_get_prev lv_ll_ins_tail \
	lv_ll_remove lv_ll_get_next lv_ll_get_tail lv_ll_is_empty lv_ll_clear

# Compile non-pixel-loop LVGL SRAM files at -Os (keeping pixel inner loops & string builtins at -O2)
LVGL_OS_OBJS := $(addprefix $(BUILD_DIR)/lvgl_arm/,\
	src/core/lv_group.o src/core/lv_obj.o src/core/lv_obj_class.o src/core/lv_obj_draw.o \
	src/core/lv_obj_event.o src/core/lv_obj_pos.o src/core/lv_obj_scroll.o src/core/lv_obj_style.o \
	src/core/lv_obj_style_gen.o src/core/lv_obj_tree.o src/core/lv_refr.o \
	src/display/lv_display.o \
	src/draw/lv_draw.o src/draw/lv_draw_buf.o src/draw/lv_draw_image.o src/draw/lv_draw_label.o \
	src/draw/lv_draw_mask.o src/draw/lv_draw_rect.o src/draw/lv_image_decoder.o \
	src/draw/sw/lv_draw_sw.o src/draw/sw/lv_draw_sw_gradient.o src/draw/sw/lv_draw_sw_img.o \
	src/draw/sw/lv_draw_sw_mask.o src/draw/sw/lv_draw_sw_mask_rect.o src/draw/sw/lv_draw_sw_transform.o \
	src/font/lv_font.o src/font/lv_font_fmt_txt.o \
	src/indev/lv_indev.o \
	src/layouts/lv_layout.o \
	src/libs/bin_decoder/lv_bin_decoder.o \
	src/misc/cache/lv_cache.o src/misc/cache/lv_cache_entry.o src/misc/cache/lv_cache_lru_rb.o \
	src/misc/cache/lv_image_cache.o src/misc/cache/lv_image_header_cache.o \
	src/misc/lv_anim.o src/misc/lv_area.o src/misc/lv_array.o src/misc/lv_color.o \
	src/misc/lv_event.o src/misc/lv_fs.o src/misc/lv_ll.o src/misc/lv_math.o \
	src/misc/lv_palette.o src/misc/lv_rb.o src/misc/lv_style.o src/misc/lv_text.o \
	src/misc/lv_timer.o src/misc/lv_utils.o \
	src/osal/lv_os.o src/osal/lv_os_none.o \
	src/stdlib/lv_mem.o src/stdlib/builtin/lv_mem_core_builtin.o src/stdlib/builtin/lv_tlsf.o \
	src/tick/lv_tick.o \
	src/widgets/bar/lv_bar.o src/widgets/image/lv_image.o src/widgets/label/lv_label.o)
$(LVGL_OS_OBJS): LVGL_CFLAGS := $(patsubst -O2,-Os,$(LVGL_CFLAGS))

$(BUILD_DIR)/lvgl_arm/%.o: $(LVGL_DIR)/%.c include/lv_conf.h include/board_config.h Makefile
	@mkdir -p $(dir $@)
	$(CLANG) $(LVGL_CFLAGS) -c $< -o $@
	@case " $(LVGL_DATA_FAST_SRCS) " in *" $(notdir $<) "*) \
		test -n "$(OBJCOPY)" || (echo "Error: llvm-objcopy not found" >&2; exit 1); \
		$(OBJCOPY) $(foreach f,$(LVGL_DATA_FAST_FNS),--rename-section .text.$(f)=.fast_ramtext.$(f)) $@ ;; \
	esac
	@case " $(LVGL_UI_FAST_SRCS) " in *" $(notdir $<) "*) \
		test -n "$(OBJCOPY)" || (echo "Error: llvm-objcopy not found" >&2; exit 1); \
		$(OBJCOPY) $(foreach f,$(LVGL_UI_FAST_FNS),--rename-section .text.$(f)=.ui_fast.text.$(f)) $@ ;; \
	esac
	@case " $(LVGL_FAST_RODATA_SRCS) " in *" $(notdir $<) "*) \
		test -n "$(OBJCOPY)" || (echo "Error: llvm-objcopy not found" >&2; exit 1); \
		$(OBJCOPY) $(foreach r,$(LVGL_FAST_RODATA),--rename-section .rodata.$(r)=.fast_rodata.$(r)) $@ ;; \
	esac
	@if [ "$(notdir $<)" = "lv_font_fmt_txt.c" ]; then \
		test -n "$(OBJCOPY)" || (echo "Error: llvm-objcopy not found" >&2; exit 1); \
		$(OBJCOPY) --rename-section .rodata.cst4=.fast_rodata.cst4 --rename-section .rodata.cst16=.fast_rodata.cst16 $@; \
	fi

$(BUILD_DIR)/liblvgl.a: $(LVGL_OBJS)
	$(AR) rcs $@ $^

$(BUILD_DIR)/lvgl_host/%.o: $(LVGL_DIR)/%.c include/lv_conf.h include/board_config.h
	@mkdir -p $(dir $@)
	$(HOST_CC) $(LVGL_HOST_CFLAGS) -c $< -o $@

$(BUILD_DIR)/liblvgl_host.a: $(LVGL_HOST_OBJS)
	$(AR) rcs $@ $^

$(BUILD_DIR)/main.o: src/main.c $(SPLASH_HDR) $(CONFIG_STAMP) include/sl6801_regs.h include/openfw.h include/openfw_ui.h include/openfw_i18n.h include/openfw_i18n_bt.h include/openfw_browse_filter.h include/openfw_power_policy.h include/openfw_exp.h include/openfw_player.h include/openfw_apmem.h include/openfw_hsprobe.h include/openfw_mode_scratch.h include/board_config.h src/ui/ui_port.h | $(BUILD_DIR)
	$(CLANG) $(CFLAGS) -c $< -o $@

$(BUILD_DIR)/%.o: src/%.c $(CONFIG_STAMP) include/sl6801_regs.h include/sl6801_rom.h include/openfw.h include/openfw_cpu1_ipc.h include/openfw_ui.h include/openfw_i18n.h include/openfw_i18n_bt.h include/openfw_browse_filter.h include/audio_dsp.h include/openfw_exp.h include/openfw_crypto.h include/openfw_wav.h include/openfw_cwx.h include/openfw_player.h include/openfw_apmem.h include/openfw_fs.h include/openfw_usb_msc.h include/openfw_xrec.h include/openfw_xrec_z.h include/openfw_hsprobe.h include/openfw_mode_scratch.h include/board_config.h include/lv_conf.h | $(BUILD_DIR)
	@mkdir -p $(dir $@)
	$(CLANG) $(CFLAGS) -c $< -o $@
	@if [ "$(notdir $<)" = "ui_fonts.c" ]; then \
		test -n "$(OBJCOPY)" || (echo "Error: llvm-objcopy not found" >&2; exit 1); \
		$(OBJCOPY) --rename-section .rodata.ui_font_sm=.fast_rodata.ui_font_sm \
		           --rename-section .rodata.ui_font_md=.fast_rodata.ui_font_md \
		           --rename-section .rodata.ui_font_lg=.fast_rodata.ui_font_lg $@; \
	fi

$(BUILD_DIR)/rtos/%.o: %.c $(CONFIG_STAMP) src/rtos/FreeRTOSConfig.h include/openfw_rtos.h | $(BUILD_DIR)
	@mkdir -p $(dir $@)
	$(CLANG) $(filter-out -Wextra,$(CFLAGS)) -Wno-unused-parameter -c $< -o $@

$(BUILD_DIR)/open_fw.elf: $(ARM_OBJS) $(BUILD_DIR)/liblvgl.a $(BT_FW_INPUTS) sl6801_firm.ld
	@test -n "$(LLD)" || (echo "Error: ld.lld not found (set LLD=/path/to/ld.lld)" >&2; exit 1)
	$(LLD) --gc-sections -T sl6801_firm.ld $(ARM_OBJS) $(BUILD_DIR)/liblvgl.a $(BT_FW_INPUTS) -o $@
ifeq ($(BT),1)
	tools/check_bt_link_roots.sh $@ bt/bt_link_roots.c
endif

$(BUILD_DIR)/ram_boot.bin: $(BUILD_DIR)/open_fw.elf
	@test -n "$(OBJCOPY)" || (echo "Error: llvm-objcopy not found (set OBJCOPY=/path/to/llvm-objcopy)" >&2; exit 1)
	$(OBJCOPY) -O binary -j .ram_boot $< $@

$(BUILD_DIR)/xip.bin: $(BUILD_DIR)/open_fw.elf
	@test -n "$(OBJCOPY)" || (echo "Error: llvm-objcopy not found (set OBJCOPY=/path/to/llvm-objcopy)" >&2; exit 1)
	$(OBJCOPY) -O binary -j .text -j .data -j .bt_data -j .bt_fast -j .ui_fast $< $@

$(BUILD_DIR)/open_fw_firm.bin: $(BUILD_DIR)/ram_boot.bin $(BUILD_DIR)/xip.bin tools/pack_firm.py
	python3 tools/pack_firm.py --ram-boot $(BUILD_DIR)/ram_boot.bin --xip $(BUILD_DIR)/xip.bin --out-firm $@

test-host: $(LVGL_DIR)/lvgl.h $(BUILD_DIR)/liblvgl_host.a tests/test_core.c include/openfw_browse_filter.h include/openfw_power_policy.h include/openfw_cpu1_ipc.h tests/test_cpu1_ipc.c tests/test_xrec_rec.c src/bench_meas.c src/crypto.c src/wav.c src/cwx.c src/exfat.c src/persist.c src/apmem.c src/usb_scsi.c src/xrec_proto.c src/xrec_z.c | $(BUILD_DIR)
	$(HOST_CC) $(HOST_CFLAGS) -DOPENFW_CPU1_IPC_HOST_ATOMIC=1 -pthread tests/test_cpu1_ipc.c -o $(BUILD_DIR)/test_cpu1_ipc
	$(BUILD_DIR)/test_cpu1_ipc
	$(HOST_CC) $(HOST_CFLAGS) tests/test_cpu1_ipc.c -o $(BUILD_DIR)/test_cpu1_ipc_volatile
	$(BUILD_DIR)/test_cpu1_ipc_volatile
	$(HOST_CC) $(HOST_CFLAGS) tests/test_core.c src/crypto.c src/wav.c src/cwx.c src/exfat.c src/persist.c src/apmem.c src/usb_scsi.c src/xrec_proto.c src/xrec_z.c -o $(BUILD_DIR)/test_core
	$(BUILD_DIR)/test_core
	dd if=/dev/zero of=$(BUILD_DIR)/test_exfat.img bs=512 count=4096 status=none
	/usr/sbin/mkfs.exfat -q -b 4096 -c 4096 $(BUILD_DIR)/test_exfat.img
	$(BUILD_DIR)/test_core --exfat-img $(BUILD_DIR)/test_exfat.img
	/usr/sbin/fsck.exfat -n $(BUILD_DIR)/test_exfat.img
	@# +XREC PUT REC,<stem>.cwx (transcript sidecar into /record) on its own fresh image
	$(HOST_CC) $(HOST_CFLAGS) tests/test_xrec_rec.c src/xrec_proto.c src/xrec_z.c src/crypto.c src/exfat.c -o $(BUILD_DIR)/test_xrec_rec
	dd if=/dev/zero of=$(BUILD_DIR)/test_xrec_rec.img bs=512 count=4096 status=none
	/usr/sbin/mkfs.exfat -q -b 4096 -c 4096 $(BUILD_DIR)/test_xrec_rec.img
	$(BUILD_DIR)/test_xrec_rec $(BUILD_DIR)/test_xrec_rec.img
	/usr/sbin/fsck.exfat -n $(BUILD_DIR)/test_xrec_rec.img
	@# the same with the bench-only +XREC:DBG and GETS byte count (OPENFW_BT_BENCH_IMAGE, src/bench_meas.c)
	$(HOST_CC) $(HOST_CFLAGS) -DOPENFW_BT_BENCH_IMAGE=1 tests/test_xrec_rec.c src/xrec_proto.c src/xrec_z.c src/crypto.c src/exfat.c \
		src/bench_meas.c -o $(BUILD_DIR)/test_xrec_rec_bench
	dd if=/dev/zero of=$(BUILD_DIR)/test_xrec_rec.img bs=512 count=4096 status=none
	/usr/sbin/mkfs.exfat -q -b 4096 -c 4096 $(BUILD_DIR)/test_xrec_rec.img
	$(BUILD_DIR)/test_xrec_rec_bench $(BUILD_DIR)/test_xrec_rec.img
	/usr/sbin/fsck.exfat -n $(BUILD_DIR)/test_xrec_rec.img
	python3 -I ../tools/test_bt_sync_xrec.py > $(BUILD_DIR)/test_bt_sync_xrec.log
	@tail -n 1 $(BUILD_DIR)/test_bt_sync_xrec.log
	@# M2 analysis tool (docs/BT_SYNC_SPEED_AND_RECORDING.md): synthetic self-test; skipped without numpy
	@if python3 -I -c 'import numpy' 2>/dev/null; then \
		python3 -I ../tools/rf_audio_check.py --self-test > $(BUILD_DIR)/test_rf_audio_check.log || \
		{ cat $(BUILD_DIR)/test_rf_audio_check.log; exit 1; }; tail -n 1 $(BUILD_DIR)/test_rf_audio_check.log; \
	else echo "rf_audio_check self-test: SKIPPED (numpy not installed)"; fi
	$(HOST_CC) $(HOST_CFLAGS) -DOPENFW_HOST_MMIO -DOPENFW_ENABLE_USB_EXP=1 -DOPENFW_UNATTENDED_DEV=1 tests/test_drivers_mmio.c \
		src/wdt_timer.c src/uart.c src/rtc.c src/pmu.c src/keys.c \
		src/sdio.c src/lcd_st7735s.c src/usb_musb.c src/usb_scsi.c src/exfat.c \
		src/exp_runner.c src/crypto.c \
		-o $(BUILD_DIR)/test_drivers_mmio
	$(BUILD_DIR)/test_drivers_mmio $(BUILD_DIR)/test_exfat.img
	$(HOST_CC) $(HOST_CFLAGS) -DOPENFW_HOST_MMIO tests/test_ui_render.c \
		src/lcd_st7735s.c src/cpu1_ui.c src/ui_spectrogram.c src/cwx.c \
		src/ui/ui_port.c src/ui/ui_theme.c src/ui/ui_fonts.c src/ui/ui_i18n.c src/ui/ui_screens.c \
		$(EEZ_SRCS) \
		$(BUILD_DIR)/liblvgl_host.a \
		-lm -o $(BUILD_DIR)/test_ui_render
	$(BUILD_DIR)/test_ui_render $(BUILD_DIR)/ui_all_screens.ppm
	@# BT=1 phone-mode UI (prompt, peer line, toasts): the same renderer with OPENFW_BT_BLUEDROID
	$(HOST_CC) $(HOST_CFLAGS) -DOPENFW_HOST_MMIO -DOPENFW_BT_BLUEDROID=1 tests/test_ui_render.c \
		src/lcd_st7735s.c src/cpu1_ui.c src/ui_spectrogram.c src/cwx.c \
		src/ui/ui_port.c src/ui/ui_theme.c src/ui/ui_fonts.c src/ui/ui_i18n.c src/ui/ui_i18n_bt.c src/ui/ui_screens.c \
		$(EEZ_SRCS) \
		$(BUILD_DIR)/liblvgl_host.a \
		-lm -o $(BUILD_DIR)/test_ui_render_bt
	$(BUILD_DIR)/test_ui_render_bt $(BUILD_DIR)/ui_all_screens_bt.ppm
	@# Text-fit gate: every visible label of ~250 UI states in all 18 languages (tests/ui_gallery.c; `make ui-gallery`
	@# renders the same states as contact sheets). Any clipped, shortened, overlapping or glyph-less text fails here.
	$(MAKE) --no-print-directory $(BUILD_DIR)/ui_gallery_bin
	@mkdir -p $(UI_GALLERY_DIR)
	$(BUILD_DIR)/ui_gallery_bin $(UI_GALLERY_DIR) --langs none --check
	$(HOST_CC) $(HOST_CFLAGS) tests/test_audio_dsp.c src/audio_dsp.c -lm -o $(BUILD_DIR)/test_audio_dsp
	$(BUILD_DIR)/test_audio_dsp
	$(HOST_CC) $(HOST_CFLAGS) -DOPENFW_HOST_MMIO tests/test_player.c src/player.c src/ui/ui_i18n.c src/wav.c src/cwx.c -o $(BUILD_DIR)/test_player
	$(BUILD_DIR)/test_player
	$(HOST_CC) $(HOST_CFLAGS) -DOPENFW_HOST_MMIO tests/test_audio_bt_mmio.c \
		src/audio_dma.c src/audio_dac.c src/audio_dsp.c src/recorder.c src/bt_rf.c \
		src/wav.c src/exfat.c src/rtc.c src/wdt_timer.c \
		-o $(BUILD_DIR)/test_audio_bt_mmio
	dd if=/dev/zero of=$(BUILD_DIR)/test_rec_exfat.img bs=512 count=4096 status=none
	/usr/sbin/mkfs.exfat -q -b 4096 -c 4096 $(BUILD_DIR)/test_rec_exfat.img
	$(BUILD_DIR)/test_audio_bt_mmio $(BUILD_DIR)/test_rec_exfat.img
	/usr/sbin/fsck.exfat -n $(BUILD_DIR)/test_rec_exfat.img
	/usr/sbin/fsck.exfat -n $(BUILD_DIR)/test_rec_exfat.img.retry
	@# Cross-mode g_openfw_mode_scratch union overlap guard (recorder.c + player.c under OPENFW_HOST_MODE_SCRATCH)
	$(HOST_CC) $(HOST_CFLAGS) -DOPENFW_HOST_MMIO -DOPENFW_HOST_MODE_SCRATCH tests/test_audio_bt_mmio.c \
		src/audio_dma.c src/audio_dac.c src/audio_dsp.c src/recorder.c src/player.c src/ui/ui_i18n.c \
		src/bt_rf.c src/wav.c src/cwx.c src/exfat.c src/rtc.c src/wdt_timer.c \
		-o $(BUILD_DIR)/test_audio_bt_mmio_scratch
	dd if=/dev/zero of=$(BUILD_DIR)/test_rec_exfat.img bs=512 count=4096 status=none
	/usr/sbin/mkfs.exfat -q -b 4096 -c 4096 $(BUILD_DIR)/test_rec_exfat.img
	$(BUILD_DIR)/test_audio_bt_mmio_scratch $(BUILD_DIR)/test_rec_exfat.img
	/usr/sbin/fsck.exfat -n $(BUILD_DIR)/test_rec_exfat.img
	@# bench recorder hooks + BASEPRI critical-section invariant (OPENFW_BT_BENCH_IMAGE, OPENFW_RTOS)
	$(HOST_CC) $(HOST_CFLAGS) -DOPENFW_HOST_MMIO -DOPENFW_BT_BENCH_IMAGE=1 -DOPENFW_RTOS=1 \
		'-DOPENFW_IRQ_SAVE(pm)=do { (pm) = openfw_host_irq_save(); } while (0)' \
		'-DOPENFW_IRQ_RESTORE(pm)=openfw_host_irq_restore(pm)' \
		-include tests/audio_bt_mmio_irq_hooks.h \
		tests/test_audio_bt_mmio.c \
		src/audio_dma.c src/audio_dac.c src/audio_dsp.c src/recorder.c src/bench_meas.c src/bt_rf.c \
		src/wav.c src/exfat.c src/rtc.c src/wdt_timer.c \
		-o $(BUILD_DIR)/test_audio_bt_mmio_bench
	dd if=/dev/zero of=$(BUILD_DIR)/test_rec_exfat.img bs=512 count=4096 status=none
	/usr/sbin/mkfs.exfat -q -b 4096 -c 4096 $(BUILD_DIR)/test_rec_exfat.img
	$(BUILD_DIR)/test_audio_bt_mmio_bench $(BUILD_DIR)/test_rec_exfat.img
	/usr/sbin/fsck.exfat -n $(BUILD_DIR)/test_rec_exfat.img
	/usr/sbin/fsck.exfat -n $(BUILD_DIR)/test_rec_exfat.img.retry
	$(HOST_CC) $(HOST_CFLAGS) -DOPENFW_HOST_MMIO tests/test_hsprobe.c src/hsprobe_log.c src/hsprobe.c \
		src/keys.c src/exfat.c -o $(BUILD_DIR)/test_hsprobe
	dd if=/dev/zero of=$(BUILD_DIR)/test_hsp_exfat.img bs=512 count=4096 status=none
	/usr/sbin/mkfs.exfat -q -b 4096 -c 4096 $(BUILD_DIR)/test_hsp_exfat.img
	$(BUILD_DIR)/test_hsprobe $(BUILD_DIR)/test_hsp_exfat.img
	/usr/sbin/fsck.exfat -n $(BUILD_DIR)/test_hsp_exfat.img

# UI gallery (tests/ui_gallery.c): every UI state rendered by the real UI code, as PNG contact sheets, plus the
# text-fit audit of all 18 languages in $(UI_GALLERY_DIR)/audit.tsv. Screenshots: UI_GALLERY_LANGS=EN,IT,... or all.
# test-host runs the audit alone, as a gate (--check: any finding fails).
UI_GALLERY_DIR   ?= $(BUILD_DIR)/ui_gallery
UI_GALLERY_LANGS ?= EN
UI_GALLERY_SRCS  := tests/ui_gallery.c src/lcd_st7735s.c src/cpu1_ui.c src/ui_spectrogram.c src/cwx.c \
	src/ui/ui_port.c src/ui/ui_theme.c src/ui/ui_fonts.c src/ui/ui_i18n.c src/ui/ui_i18n_bt.c src/ui/ui_screens.c \
	$(EEZ_SRCS)

$(BUILD_DIR)/ui_gallery_bin: $(LVGL_DIR)/lvgl.h $(BUILD_DIR)/liblvgl_host.a $(UI_GALLERY_SRCS) tests/ui_lcd_mock.h \
		include/openfw_ui.h include/openfw_i18n.h include/openfw_i18n_bt.h | $(BUILD_DIR)
	$(HOST_CC) $(HOST_CFLAGS) -DOPENFW_HOST_MMIO -DOPENFW_BT_BLUEDROID=1 $(UI_GALLERY_SRCS) \
		$(BUILD_DIR)/liblvgl_host.a -lm -o $@

ui-gallery: $(BUILD_DIR)/ui_gallery_bin
	@mkdir -p $(UI_GALLERY_DIR)
	@rm -f $(UI_GALLERY_DIR)/*.ppm $(UI_GALLERY_DIR)/sheet_*.png
	$(BUILD_DIR)/ui_gallery_bin $(UI_GALLERY_DIR) --langs $(UI_GALLERY_LANGS)
	python3 tools/ui_gallery_sheets.py $(UI_GALLERY_DIR)

test-host-san:
	$(MAKE) test-host HOST_CFLAGS="$(HOST_CFLAGS) -fsanitize=undefined,address -fno-omit-frame-pointer" LVGL_HOST_CFLAGS="$(LVGL_HOST_CFLAGS) -fsanitize=undefined,address -fno-omit-frame-pointer" BUILD_DIR="$(BUILD_DIR)_san"

update-up: $(BUILD_DIR)/ram_boot.bin $(BUILD_DIR)/xip.bin tools/pack_firm.py
	@test -f "$(STOCK_DUMP)" || (echo "Error: $(STOCK_DUMP) not found" >&2; exit 1)
	@test -z "$(HCI_PROBE_QEMU_ONLY)" -o -z "$(filter $(abspath ../dumps),$(abspath $(dir $(OUT_BIN)) $(dir $(OUT_UP))))" \
		|| (echo "Error: QEMU-only probe image (HCI_PROBE_AUTORUN / HCI_PROBE_WAIVE_LIVENESS): set OUT_BIN and OUT_UP outside ../dumps" >&2; exit 1)
	python3 tools/pack_firm.py --ram-boot $(BUILD_DIR)/ram_boot.bin --xip $(BUILD_DIR)/xip.bin \
		--out-firm $(BUILD_DIR)/open_fw_firm.bin \
		--base-hlkj $(STOCK_DUMP) \
		--out-bin $(OUT_BIN) \
		--out-update-up $(OUT_UP)
	python3 ../tools/inspect_fw.py $(OUT_BIN)

qemu-stub: $(BUILD_DIR)/qemu_boot_stub.bin

$(BUILD_DIR)/qemu_boot_stub.bin: tools/qemu_boot_stub.S | $(BUILD_DIR)
	@test -n "$(LLD)" || (echo "Error: ld.lld not found (set LLD=/path/to/ld.lld)" >&2; exit 1)
	@test -n "$(OBJCOPY)" || (echo "Error: llvm-objcopy not found (set OBJCOPY=/path/to/llvm-objcopy)" >&2; exit 1)
	$(CLANG) --target=thumbv7em-none-eabi -mcpu=cortex-m4 -mfpu=fpv4-sp-d16 -mfloat-abi=hard -mthumb -c $< -o $(BUILD_DIR)/qemu_boot_stub.o
	$(LLD) -Ttext=0x10000000 -e _qemu_stub_vectors $(BUILD_DIR)/qemu_boot_stub.o -o $(BUILD_DIR)/qemu_boot_stub.elf
	$(OBJCOPY) -O binary $(BUILD_DIR)/qemu_boot_stub.elf $@

test-qemu: all update-up $(BUILD_DIR)/qemu_boot_stub.bin
	python3 tools/run_qemu.py --elf $(BUILD_DIR)/open_fw.elf --stub $(BUILD_DIR)/qemu_boot_stub.bin --flash $(OUT_BIN)

-include bt/host_tests.mk

# FreeRTOS scheduler/primitives self-test + normal boot checks on the SL6801 QEMU model, RTOS without Bluetooth (BT=0;
# the BT=1 image has its own gate, test-qemu-bt).
# Usage: make -C open_fw test-qemu-rtos   (needs tools/setup_qemu.sh + ../dumps/*)
RTOS_QEMU_DIR ?= /tmp/sl6801_openfw_rtos_selftest
test-qemu-rtos:
	$(MAKE) update-up qemu-stub BT=0 RTOS=1 RTOS_SELFTEST=1 BUILD_DIR=$(RTOS_QEMU_DIR)
	python3 tools/run_qemu.py --elf $(RTOS_QEMU_DIR)/open_fw.elf --stub $(RTOS_QEMU_DIR)/qemu_boot_stub.bin \
		--flash $(OUT_BIN) --skip-keys --png-out $(RTOS_QEMU_DIR)/qemu_lcd.png

# Same gate for the BT=1 image (Bluedroid linked; BT is not started at boot).
BT_QEMU_DIR ?= /tmp/sl6801_openfw_bt_selftest
test-qemu-bt:
	$(MAKE) update-up qemu-stub BT=1 RTOS_SELFTEST=1 BUILD_DIR=$(BT_QEMU_DIR)
	python3 tools/run_qemu.py --elf $(BT_QEMU_DIR)/open_fw.elf --stub $(BT_QEMU_DIR)/qemu_boot_stub.bin \
		--flash $(OUT_BIN) --skip-keys --png-out $(BT_QEMU_DIR)/qemu_lcd.png

# Exp 1 probe image (BT=1 HCI_PROBE=1). QEMU has no RW-BT controller: the probe must report the IRQ-26
# liveness timeout, recover once, abort cleanly, put IRQ 26's priority back and release RW-BT (claimed=0),
# then write its log copy to the SD card (HCIPROBE.LOG), while the boot checks and the RTOS self-test still pass.
# HCI_PROBE_AUTORUN=1 (stage A; 2 = stage A + B): the blank QEMU SD card has no HCIPROBE.RUN request (the trigger
# itself is host-tested in test-bt-port). These images are written to their BUILD_DIR, never to ../dumps (update-up
# refuses that), and refuse to run on a part with programmed eFuses (HCIP OFF trig=qemu_only_on_silicon).
HCIPROBE_QEMU_DIR ?= /tmp/sl6801_openfw_hciprobe
test-qemu-hciprobe:
	$(MAKE) update-up qemu-stub BT=1 HCI_PROBE=1 HCI_PROBE_AUTORUN=1 RTOS_SELFTEST=1 BUILD_DIR=$(HCIPROBE_QEMU_DIR) \
		OUT_BIN=$(HCIPROBE_QEMU_DIR)/firmware_2M_qemu_only.bin OUT_UP=$(HCIPROBE_QEMU_DIR)/update_qemu_only.up
	python3 tools/run_qemu.py --elf $(HCIPROBE_QEMU_DIR)/open_fw.elf --stub $(HCIPROBE_QEMU_DIR)/qemu_boot_stub.bin \
		--flash $(HCIPROBE_QEMU_DIR)/firmware_2M_qemu_only.bin --skip-keys --png-out $(HCIPROBE_QEMU_DIR)/qemu_lcd.png \
		--expect-log "HCIP BEGIN" --expect-log "trig=autorun" --expect-log "HCIP TIMEOUT what=irq26" \
		--expect-log "claimed=0 owner=0 lockout=0" --expect-log "HCIP END st=ABORT" \
		--expect-log "HCIP LOGFILE file=HCIPROBE.LOG st=OK"

# Dev check of the probe's full sequence (stage A reads, idle window, 5 restarts; stage B writes, read-backs, scan
# windows; log volume) under QEMU: the IRQ-26 liveness check and stage B's ROM replies (QEMU's ROM never answers a
# forwarded command) are waived (logged waived=1), the scan window is 3 s. Separate BUILD_DIR, which also holds its
# 2 MB image (never ../dumps).
HCIPROBE_FULL_QEMU_DIR ?= /tmp/sl6801_openfw_hciprobe_full
test-qemu-hciprobe-full:
	$(MAKE) update-up qemu-stub BT=1 HCI_PROBE=1 HCI_PROBE_WAIVE_LIVENESS=1 HCI_PROBE_AUTORUN=2 RTOS_SELFTEST=1 \
		BUILD_DIR=$(HCIPROBE_FULL_QEMU_DIR) \
		OUT_BIN=$(HCIPROBE_FULL_QEMU_DIR)/firmware_2M_qemu_only.bin OUT_UP=$(HCIPROBE_FULL_QEMU_DIR)/update_qemu_only.up
	python3 tools/run_qemu.py --elf $(HCIPROBE_FULL_QEMU_DIR)/open_fw.elf --stub $(HCIPROBE_FULL_QEMU_DIR)/qemu_boot_stub.bin \
		--flash $(HCIPROBE_FULL_QEMU_DIR)/firmware_2M_qemu_only.bin --skip-keys --png-out $(HCIPROBE_FULL_QEMU_DIR)/qemu_lcd.png --expect-seconds 150 \
		--expect-log "HCIP RESTART i=5" --expect-log "trig=autorun cpu_pm=700 cpu_n=10" --expect-log "HCIP WIN w=scan" \
		--expect-log "HCIP STAGE s=B st=DONE" --expect-log "HCIP STACK ctrl_size=4096" \
		--expect-log "claimed=0 owner=0 lockout=0" --expect-log "HCIP END st=DONE" \
		--expect-log "HCIP LOGFILE file=HCIPROBE.LOG st=OK"

WASM_BUILD_DIR := $(BUILD_DIR)_wasm
WASM_OUT       := ../web_emu/openfw.wasm
WASM_CFLAGS    := --target=wasm32 -Os -Wall -Wextra -Werror -MMD -MP -ffreestanding -fno-builtin \
                  -fno-stack-protector -DOPENFW_HOST_MMIO -DOPENFW_WASM=1 \
                  -Iinclude -Isrc/ui -Isrc/ui/eez $(LVGL_INC) -I$(BUILD_DIR)
WASM_LVGL_CFLAGS := --target=wasm32 -O2 -ffreestanding -fno-builtin -fno-stack-protector \
                    -DOPENFW_WASM=1 -Wno-unused-parameter -Wno-sign-compare -Iinclude $(LVGL_INC)
# No-BT configuration whatever BT is (audio_out.c / ui_i18n_bt.c are BT=1 only; WASM_CFLAGS has no OPENFW_BT_BLUEDROID).
WASM_SRCS      := $(filter-out src/startup.c,$(CORE_SRCS)) wasm/wasm_platform.c
WASM_OBJS      := $(patsubst %.c,$(WASM_BUILD_DIR)/%.o,$(WASM_SRCS))
WASM_LVGL_OBJS := $(patsubst $(LVGL_DIR)/%.c,$(WASM_BUILD_DIR)/lvgl/%.o,$(LVGL_SRCS))

$(WASM_BUILD_DIR)/lvgl/%.o: $(LVGL_DIR)/%.c include/lv_conf.h include/board_config.h
	@mkdir -p $(dir $@)
	$(CLANG) $(WASM_LVGL_CFLAGS) -c $< -o $@

$(WASM_BUILD_DIR)/src/main.o: src/main.c $(SPLASH_HDR) $(CONFIG_STAMP) include/sl6801_regs.h include/openfw.h include/openfw_ui.h include/openfw_i18n.h include/openfw_browse_filter.h include/openfw_exp.h include/openfw_player.h include/openfw_apmem.h include/openfw_hsprobe.h include/board_config.h src/ui/ui_port.h | $(BUILD_DIR)
	@mkdir -p $(dir $@)
	$(CLANG) $(WASM_CFLAGS) -c $< -o $@

$(WASM_BUILD_DIR)/%.o: %.c $(CONFIG_STAMP) include/sl6801_regs.h include/sl6801_rom.h include/openfw.h include/openfw_cpu1_ipc.h include/openfw_ui.h include/openfw_i18n.h include/openfw_browse_filter.h include/audio_dsp.h include/openfw_exp.h include/openfw_crypto.h include/openfw_wav.h include/openfw_cwx.h include/openfw_player.h include/openfw_apmem.h include/openfw_fs.h include/openfw_usb_msc.h include/openfw_xrec.h include/openfw_xrec_z.h include/openfw_hsprobe.h include/board_config.h include/lv_conf.h | $(BUILD_DIR)
	@mkdir -p $(dir $@)
	$(CLANG) $(WASM_CFLAGS) -c $< -o $@

$(WASM_OUT): $(LVGL_DIR)/lvgl.h $(WASM_OBJS) $(WASM_LVGL_OBJS)
	@test -n "$(WASM_LD)" || (echo "Error: wasm-ld not found (set WASM_LD=/path/to/wasm-ld)" >&2; exit 1)
	@mkdir -p $(dir $@)
	$(WASM_LD) --no-entry --gc-sections --allow-undefined --stack-first -z stack-size=65536 \
		--export-dynamic $(WASM_OBJS) $(WASM_LVGL_OBJS) -o $@
	@ls -lh $@

wasm: $(WASM_OUT)

-include $(ARM_OBJS:.o=.d) $(WASM_OBJS:.o=.d)

clean:
	rm -rf $(BUILD_DIR) $(WASM_BUILD_DIR)
