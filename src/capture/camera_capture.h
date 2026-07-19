#ifndef CAMERA_CAPTURE_H
#define CAMERA_CAPTURE_H

#include <pthread.h>
#include <stddef.h>
#include <stdint.h>
#include <linux/videodev2.h>

#include "capture/frame_queue.h"

#define CAMERA_DEFAULT_BUFFER_COUNT 4

/*
 * camera_mmap_buffer_t
 * 保存一个 V4L2 缓冲区映射到用户态后的地址和长度。
 *
 * RK3566 常见摄像头格式 NV12 可能以多平面方式上报，因此这里按
 * VIDEO_MAX_PLANES 预留每个 plane 的 mmap 地址和大小。
 */
 //地址加长度的结构
typedef struct camera_mmap_buffer {
    /* 每个 V4L2 plane 的 mmap 起始地址，由 VIDIOC_QUERYBUF + mmap 得到。 */
    void *start[VIDEO_MAX_PLANES];
    /* 每个 V4L2 plane 的映射长度，用于拷贝帧数据和 munmap 释放。 */
    size_t length[VIDEO_MAX_PLANES];
} camera_mmap_buffer_t;

/*
 * camera_config_t
 * 摄像头初始化参数，由 main 或上层业务传入 camera_init。
 */
typedef struct camera_config {
    /* V4L2 设备节点，例如 /dev/video0。 */
    const char *dev_name;
    /* 期望宽度；<=0 时 camera_init 使用默认 1280。 */
    int width;
    /* 期望高度；<=0 时 camera_init 使用默认 720。 */
    int height;
    /* 期望帧率；<=0 时 camera_init 使用默认 30fps。 */
    int fps;
    /* 期望申请的 V4L2 mmap 缓冲区数量；<=0 时使用 CAMERA_DEFAULT_BUFFER_COUNT。 */
    int buffer_count;
    /* 采集线程输出帧的目标队列，必须由调用者提前创建。 */
    frame_queue_t *frame_queue;
} camera_config_t;

/*
 * camera_context_t
 * 摄像头运行时上下文，记录设备状态、实际格式、线程状态和 mmap 缓冲区。
 *
 * 这个结构体由调用者分配，但字段由 camera_init/camera_start/camera_stop/
 * camera_deinit 管理；业务代码通常不需要直接修改这些字段。
 */
typedef struct camera_context {
    /* 打开的 V4L2 设备 fd；未打开或已关闭时为 -1。 */
    int fd;
    /* VIDIOC_S_FMT 后驱动实际确认的宽度。 */
    int width;
    /* VIDIOC_S_FMT 后驱动实际确认的高度。 */
    int height;
    /* 请求设置的帧率，驱动可能不完全保证。 */
    int fps;
    /* 实际像素格式 FourCC，例如 V4L2_PIX_FMT_NV12。 */
    uint32_t pixelformat;
    /* 多平面格式的 plane 数量，用于 DQBUF/QBUF 和数据拷贝。 */
    unsigned int num_planes;
    /* VIDIOC_G_FMT 返回的各 plane 行跨度。 */
    unsigned int plane_strides[VIDEO_MAX_PLANES];

    /* 采集线程循环标志，camera_stop 会清零让线程退出。 */
    int running;
    /* 是否已经对设备执行 VIDIOC_STREAMON。 */
    int streaming;
    /* pthread_create 是否成功，用于判断是否需要 pthread_join。 */
    int thread_started;
    /* 后台采集线程句柄。 */
    pthread_t thread;

    /* mmap 后的 V4L2 buffer 数组。 */
    camera_mmap_buffer_t *buffers;
    /* 驱动实际分配的 buffer 数量。 */
    unsigned int buffer_count;

    /* 采集线程写入的帧队列，不拥有队列本身的生命周期。 */
    frame_queue_t *frame_queue;
} camera_context_t;

/* 打开摄像头、检查能力、设置格式，并申请/mmap V4L2 缓冲区。 */
int camera_init(camera_context_t *ctx, const camera_config_t *cfg);

/* 开启 V4L2 stream，并启动后台采集线程向 frame_queue 推帧。 */
int camera_start(camera_context_t *ctx);

/* 停止采集线程并关闭 V4L2 stream，保留已初始化资源以便随后 deinit。 */
int camera_stop(camera_context_t *ctx);

/* 释放 mmap 缓冲区、归还 V4L2 buffer、关闭设备 fd。 */
void camera_deinit(camera_context_t *ctx);

#endif
