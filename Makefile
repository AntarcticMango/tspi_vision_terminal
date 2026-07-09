CROSS_COMPILE ?= /work/linux/buildroot/output/rockchip_rk3566/host/bin/aarch64-buildroot-linux-gnu-
CC := $(CROSS_COMPILE)gcc

# 让 gcc 自己告诉我们 sysroot 在哪
SYSROOT ?= $(shell $(CC) -print-sysroot)

TARGET = rk_capture_demo

OBJS = main.o \
       camera_capture.o \
       frame_queue.o \
       udp_streamer.o

CFLAGS += -Wall -Wextra -O2 -pthread
CFLAGS += --sysroot=$(SYSROOT)

LDFLAGS += --sysroot=$(SYSROOT)
LDFLAGS += -L$(SYSROOT)/usr/lib
LDFLAGS += -Wl,-rpath-link,$(SYSROOT)/usr/lib

LDLIBS += -pthread

# ==============================
# Enable MPP + RTSP:
# make ENABLE_MPP_RTSP=1
# ==============================
ifeq ($(ENABLE_MPP_RTSP),1)
CFLAGS += -DENABLE_MPP_RTSP
CFLAGS += -I$(SYSROOT)/usr/include/rockchip

OBJS += mpp_h264_rtsp.o \
        rtsp_h264_server.o

LDLIBS += -lrockchip_mpp
endif

$(TARGET): $(OBJS)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $^ $(LDLIBS)

%.o: %.c
	$(CC) $(CFLAGS) -c -o $@ $<

clean:
	rm -f $(TARGET) $(OBJS)

print:
	@echo "CC      = $(CC)"
	@echo "SYSROOT = $(SYSROOT)"
	@echo "CFLAGS  = $(CFLAGS)"
	@echo "LDFLAGS = $(LDFLAGS)"
	@echo "LDLIBS  = $(LDLIBS)"
	@echo "OBJS    = $(OBJS)"

.PHONY: clean print