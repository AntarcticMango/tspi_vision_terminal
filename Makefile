CROSS_COMPILE ?= /work/linux/buildroot/output/rockchip_rk3566/host/bin/aarch64-buildroot-linux-gnu-

CC  := $(CROSS_COMPILE)gcc
GDB := $(CROSS_COMPILE)gdb

SYSROOT ?= $(shell $(CC) -print-sysroot)

TARGET := rk_capture_demo
BUILD_DIR := build
HOST_CC ?= cc
HOST_TEST_BUILD_DIR ?= /tmp/rk_capture_thread_project_tests

# ── 源文件按子系统目录组织 ──────────────────────────────────
# .o 输出到 build/<subdir>/，保持与源码目录一一对应

OBJS := $(BUILD_DIR)/app/main.o \
        $(BUILD_DIR)/capture/camera_capture.o \
        $(BUILD_DIR)/capture/camera_controls.o \
        $(BUILD_DIR)/capture/frame_queue.o \
        $(BUILD_DIR)/streaming/udp_streamer.o \
        $(BUILD_DIR)/common/app_stats.o \
        $(BUILD_DIR)/common/utils.o

# ── 编译模式 ────────────────────────────────────────────────

DEBUG ?= 0
ENABLE_MPP_RTSP ?= 1
ENABLE_HTTP_CONTROL ?= 1
ENABLE_JPEG_PREVIEW ?= 1
ENABLE_AUDIO_RECORDING ?= 1

CPPFLAGS += --sysroot=$(SYSROOT)
CPPFLAGS += -Isrc

CFLAGS += -Wall
CFLAGS += -Wextra
CFLAGS += -pthread
CFLAGS += -MMD -MP

ifeq ($(DEBUG),1)
CPPFLAGS += -DDEBUG
CFLAGS += -g3
CFLAGS += -O0
CFLAGS += -fno-omit-frame-pointer
else
CFLAGS += -O2
endif

LDFLAGS += --sysroot=$(SYSROOT)
LDFLAGS += -L$(SYSROOT)/usr/lib
LDFLAGS += -Wl,-rpath-link,$(SYSROOT)/usr/lib

LDLIBS += -pthread

ifeq ($(ENABLE_HTTP_CONTROL),1)
CPPFLAGS += -DENABLE_HTTP_CONTROL
OBJS += $(BUILD_DIR)/server/http_control_server.o \
        $(BUILD_DIR)/server/http_control_page.o \
        $(BUILD_DIR)/common/system_metrics.o \
        $(BUILD_DIR)/recording/recording_catalog.o
endif

ifeq ($(ENABLE_JPEG_PREVIEW),1)
CPPFLAGS += -DENABLE_JPEG_PREVIEW
OBJS += $(BUILD_DIR)/preview/preview_frame_store.o \
        $(BUILD_DIR)/preview/jpeg_preview.o
LDLIBS += -ljpeg
endif

ifeq ($(ENABLE_MPP_RTSP),1)
CPPFLAGS += -DENABLE_MPP_RTSP
CPPFLAGS += -I$(SYSROOT)/usr/include/rockchip
OBJS += $(BUILD_DIR)/streaming/mpp_h264_rtsp.o \
        $(BUILD_DIR)/streaming/rtsp_h264_server.o \
        $(BUILD_DIR)/recording/h264_recorder.o \
        $(BUILD_DIR)/recording/fmp4_muxer.o \
        $(BUILD_DIR)/recording/recording_storage.o
LDLIBS += -lrockchip_mpp
endif

ifeq ($(ENABLE_AUDIO_RECORDING),1)
ifneq ($(ENABLE_MPP_RTSP),1)
$(error ENABLE_AUDIO_RECORDING=1 requires ENABLE_MPP_RTSP=1)
endif
CPPFLAGS += -DENABLE_AUDIO_RECORDING
OBJS += $(BUILD_DIR)/audio/audio_capture.o \
        $(BUILD_DIR)/audio/fdk_aac_encoder.o
LDLIBS += -lasound -lfdk-aac
endif

DEPS := $(OBJS:.o=.d)

# ── 顶层目标 ────────────────────────────────────────────────

$(BUILD_DIR)/$(TARGET): $(OBJS)
	$(CC) $(LDFLAGS) -o $@ $^ $(LDLIBS)

# ── 编译规则：源码路径 → build 路径 ─────────────────────

# app/
$(BUILD_DIR)/app/%.o: src/app/%.c | $(BUILD_DIR)/app
	$(CC) $(CPPFLAGS) $(CFLAGS) -c -o $@ $<

# capture/
$(BUILD_DIR)/capture/%.o: src/capture/%.c | $(BUILD_DIR)/capture
	$(CC) $(CPPFLAGS) $(CFLAGS) -c -o $@ $<

# common/
$(BUILD_DIR)/common/%.o: src/common/%.c | $(BUILD_DIR)/common
	$(CC) $(CPPFLAGS) $(CFLAGS) -c -o $@ $<

# streaming/
$(BUILD_DIR)/streaming/%.o: src/streaming/%.c | $(BUILD_DIR)/streaming
	$(CC) $(CPPFLAGS) $(CFLAGS) -c -o $@ $<

# recording/
$(BUILD_DIR)/recording/%.o: src/recording/%.c | $(BUILD_DIR)/recording
	$(CC) $(CPPFLAGS) $(CFLAGS) -c -o $@ $<

# audio/
$(BUILD_DIR)/audio/%.o: src/audio/%.c | $(BUILD_DIR)/audio
	$(CC) $(CPPFLAGS) $(CFLAGS) -c -o $@ $<

# preview/
$(BUILD_DIR)/preview/%.o: src/preview/%.c | $(BUILD_DIR)/preview
	$(CC) $(CPPFLAGS) $(CFLAGS) -c -o $@ $<

# server/
$(BUILD_DIR)/server/%.o: src/server/%.c | $(BUILD_DIR)/server
	$(CC) $(CPPFLAGS) $(CFLAGS) -c -o $@ $<

# ── 确保 build 子目录存在 ─────────────────────────────────

$(BUILD_DIR)/app $(BUILD_DIR)/capture $(BUILD_DIR)/common \
$(BUILD_DIR)/streaming $(BUILD_DIR)/recording $(BUILD_DIR)/preview \
$(BUILD_DIR)/server $(BUILD_DIR)/audio:
	mkdir -p $@

# ── 便捷目标 ────────────────────────────────────────────────

debug:
	$(MAKE) clean
	$(MAKE) DEBUG=1 ENABLE_MPP_RTSP=$(ENABLE_MPP_RTSP) \
		ENABLE_AUDIO_RECORDING=$(ENABLE_AUDIO_RECORDING)

release:
	$(MAKE) clean
	$(MAKE) DEBUG=0 ENABLE_MPP_RTSP=$(ENABLE_MPP_RTSP) \
		ENABLE_AUDIO_RECORDING=$(ENABLE_AUDIO_RECORDING)

clean:
	rm -rf $(BUILD_DIR)

$(BUILD_DIR)/tests/camera_controls_test: tests/camera_controls_test.c \
        src/capture/camera_controls.c src/capture/camera_controls.h
	mkdir -p $(BUILD_DIR)/tests
	$(HOST_CC) -std=gnu11 -D_GNU_SOURCE -Wall -Wextra -Werror -O0 -g3 \
		-pthread -Isrc -o $@ tests/camera_controls_test.c \
		src/capture/camera_controls.c

test-camera-controls: $(BUILD_DIR)/tests/camera_controls_test
	$(BUILD_DIR)/tests/camera_controls_test

$(HOST_TEST_BUILD_DIR)/fmp4_muxer_test: tests/fmp4_muxer_test.c \
        src/recording/fmp4_muxer.c src/recording/fmp4_muxer.h \
        src/common/utils.c
	mkdir -p $(HOST_TEST_BUILD_DIR)
	$(HOST_CC) -std=gnu11 -D_GNU_SOURCE -Wall -Wextra -Werror -O0 -g3 \
		-Isrc -Isrc/recording -o $@ tests/fmp4_muxer_test.c \
		src/recording/fmp4_muxer.c src/common/utils.c

test-fmp4: $(HOST_TEST_BUILD_DIR)/fmp4_muxer_test
	$(HOST_TEST_BUILD_DIR)/fmp4_muxer_test

$(HOST_TEST_BUILD_DIR)/recording_storage_test: tests/recording_storage_test.c \
        src/recording/recording_storage.c src/recording/recording_storage.h
	mkdir -p $(HOST_TEST_BUILD_DIR)
	$(HOST_CC) -std=gnu11 -D_GNU_SOURCE -Wall -Wextra -Werror -O0 -g3 \
		-pthread -Isrc -o $@ tests/recording_storage_test.c \
		src/recording/recording_storage.c

$(HOST_TEST_BUILD_DIR)/h264_recorder_test: tests/h264_recorder_test.c \
        src/recording/h264_recorder.c src/recording/h264_recorder.h \
        src/recording/fmp4_muxer.c src/recording/recording_catalog.c \
        src/common/utils.c
	mkdir -p $(HOST_TEST_BUILD_DIR)
	$(HOST_CC) -std=gnu11 -D_GNU_SOURCE -Wall -Wextra -Werror -O0 -g3 \
		-pthread -Isrc -Isrc/recording -o $@ tests/h264_recorder_test.c \
		src/recording/h264_recorder.c src/recording/fmp4_muxer.c \
		src/recording/recording_catalog.c src/common/utils.c

test-recording-storage: $(HOST_TEST_BUILD_DIR)/recording_storage_test
	$(HOST_TEST_BUILD_DIR)/recording_storage_test

test-recording-hotplug: $(HOST_TEST_BUILD_DIR)/h264_recorder_test
	$(HOST_TEST_BUILD_DIR)/h264_recorder_test

test-storage: test-recording-storage test-recording-hotplug

$(HOST_TEST_BUILD_DIR)/rtsp_av_sync_test: tests/rtsp_av_sync_test.c \
        src/streaming/rtsp_h264_server.c src/streaming/rtsp_h264_server.h \
        src/common/utils.c src/common/utils.h
	mkdir -p $(HOST_TEST_BUILD_DIR)
	$(HOST_CC) -std=gnu11 -D_GNU_SOURCE -Wall -Wextra -Werror -O0 -g3 \
		-pthread -Isrc -o $@ tests/rtsp_av_sync_test.c \
		src/streaming/rtsp_h264_server.c src/common/utils.c

test-rtsp-av-sync: $(HOST_TEST_BUILD_DIR)/rtsp_av_sync_test
	$(HOST_TEST_BUILD_DIR)/rtsp_av_sync_test

print:
	@echo "CC              = $(CC)"
	@echo "SYSROOT         = $(SYSROOT)"
	@echo "DEBUG           = $(DEBUG)"
	@echo "ENABLE_MPP_RTSP = $(ENABLE_MPP_RTSP)"
	@echo "ENABLE_HTTP_CONTROL = $(ENABLE_HTTP_CONTROL)"
	@echo "ENABLE_JPEG_PREVIEW = $(ENABLE_JPEG_PREVIEW)"
	@echo "ENABLE_AUDIO_RECORDING = $(ENABLE_AUDIO_RECORDING)"
	@echo "CPPFLAGS        = $(CPPFLAGS)"
	@echo "CFLAGS          = $(CFLAGS)"
	@echo "LDFLAGS         = $(LDFLAGS)"
	@echo "LDLIBS          = $(LDLIBS)"
	@echo "OBJS            = $(OBJS)"

-include $(DEPS)

.PHONY: clean print debug release test-camera-controls test-fmp4 \
	test-recording-storage test-recording-hotplug test-storage \
	test-rtsp-av-sync
