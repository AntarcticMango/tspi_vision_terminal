CROSS_COMPILE ?= /work/linux/buildroot/output/rockchip_rk3566/host/bin/aarch64-buildroot-linux-gnu-

CC  := $(CROSS_COMPILE)gcc
GDB := $(CROSS_COMPILE)gdb

# 让交叉编译器自动给出 sysroot
SYSROOT ?= $(shell $(CC) -print-sysroot)

TARGET := rk_capture_demo

OBJS := main.o \
        camera_capture.o \
        frame_queue.o \
        udp_streamer.o \
        app_stats.o

# ==============================
# 编译模式
#
# 调试版本：
# make DEBUG=1
#
# 调试 MPP + RTSP：
# make DEBUG=1 ENABLE_MPP_RTSP=1
#
# 发布版本：
# make
# make ENABLE_MPP_RTSP=1
# ==============================

DEBUG ?= 0
ENABLE_HTTP_CONTROL ?= 1
ENABLE_JPEG_PREVIEW ?= 1

# 预处理参数：宏定义、头文件目录
CPPFLAGS += --sysroot=$(SYSROOT)

# 所有模式共用的编译参数
CFLAGS += -Wall
CFLAGS += -Wextra
CFLAGS += -pthread

# 自动生成头文件依赖文件 .d
CFLAGS += -MMD -MP

ifeq ($(DEBUG),1)

# 调试版本
CPPFLAGS += -DDEBUG

# -g3：生成完整调试信息
# -O0：关闭优化，方便逐行调试
# -fno-omit-frame-pointer：保留栈帧，方便查看调用栈
CFLAGS += -g3
CFLAGS += -O0
CFLAGS += -fno-omit-frame-pointer

else

# 发布版本
CFLAGS += -O2

endif

# 链接参数
LDFLAGS += --sysroot=$(SYSROOT)
LDFLAGS += -L$(SYSROOT)/usr/lib
LDFLAGS += -Wl,-rpath-link,$(SYSROOT)/usr/lib

LDLIBS += -pthread

ifeq ($(ENABLE_HTTP_CONTROL),1)
CPPFLAGS += -DENABLE_HTTP_CONTROL
OBJS += http_control_server.o \
        http_control_page.o \
        system_metrics.o \
        recording_catalog.o
endif

ifeq ($(ENABLE_JPEG_PREVIEW),1)
CPPFLAGS += -DENABLE_JPEG_PREVIEW
OBJS += preview_frame_store.o \
        jpeg_preview.o
LDLIBS += -ljpeg
endif

# ==============================
# Enable MPP + RTSP
#
# make ENABLE_MPP_RTSP=1
# ==============================

ifeq ($(ENABLE_MPP_RTSP),1)

CPPFLAGS += -DENABLE_MPP_RTSP
CPPFLAGS += -I$(SYSROOT)/usr/include/rockchip

OBJS += mpp_h264_rtsp.o \
        rtsp_h264_server.o \
        h264_recorder.o \
        fmp4_muxer.o \
        recording_storage.o

LDLIBS += -lrockchip_mpp

endif

# 所有目标文件对应的依赖文件
DEPS := $(OBJS:.o=.d)

# 链接最终程序
$(TARGET): $(OBJS)
	$(CC) $(LDFLAGS) -o $@ $^ $(LDLIBS)

# 编译每个 C 文件
%.o: %.c
	$(CC) $(CPPFLAGS) $(CFLAGS) -c -o $@ $<

# 生成纯调试版本
debug:
	$(MAKE) clean
	$(MAKE) DEBUG=1 ENABLE_MPP_RTSP=$(ENABLE_MPP_RTSP)

# 生成发布版本
release:
	$(MAKE) clean
	$(MAKE) DEBUG=0 ENABLE_MPP_RTSP=$(ENABLE_MPP_RTSP)

clean:
	rm -f $(TARGET)
	rm -f *.o
	rm -f *.d

print:
	@echo "CC              = $(CC)"
	@echo "GDB             = $(GDB)"
	@echo "SYSROOT         = $(SYSROOT)"
	@echo "DEBUG           = $(DEBUG)"
	@echo "ENABLE_MPP_RTSP = $(ENABLE_MPP_RTSP)"
	@echo "ENABLE_HTTP_CONTROL = $(ENABLE_HTTP_CONTROL)"
	@echo "ENABLE_JPEG_PREVIEW = $(ENABLE_JPEG_PREVIEW)"
	@echo "CPPFLAGS        = $(CPPFLAGS)"
	@echo "CFLAGS          = $(CFLAGS)"
	@echo "LDFLAGS         = $(LDFLAGS)"
	@echo "LDLIBS          = $(LDLIBS)"
	@echo "OBJS            = $(OBJS)"

# 自动加载头文件依赖
-include $(DEPS)

.PHONY: clean print debug release
