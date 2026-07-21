#ifndef FRAME_QUEUE_H
#define FRAME_QUEUE_H

#include <stddef.h>
#include <stdint.h>
#include <sys/time.h>
#include <linux/videodev2.h>

#define FRAME_QUEUE_OK       0
#define FRAME_QUEUE_STOPPED -1
#define FRAME_QUEUE_TIMEOUT  1

/*
 * video_frame_t
 * 一帧已经从 V4L2 mmap buffer 复制出来的视频数据。
 *
 * frame_queue_push 成功后 data 所有权转移给队列；frame_queue_pop_timeout
 * 成功后所有权转移给调用者，调用者用完必须调用 video_frame_free。
 */
typedef struct video_frame {
    /* 帧数据连续内存，可能由多个 V4L2 plane 拼接而成。 */
    uint8_t *data;
    /* data 的总字节数。 */
    size_t size;

    /* 当前帧宽度。 */
    int width;
    /* 当前帧高度。 */
    int height;
    /* 当前帧 FourCC 像素格式，例如 V4L2_PIX_FMT_NV12。 */
    uint32_t pixelformat;

    /* V4L2 plane 布局；预览等消费者用它正确处理带 stride 的 NV12。 */
    unsigned int num_planes;
    size_t plane_offsets[VIDEO_MAX_PLANES];
    unsigned int plane_strides[VIDEO_MAX_PLANES];

    /* 驱动提供的帧序号，可用于检测丢帧或统计。 */
    uint32_t sequence;
    /* 驱动提供的采集时间戳。 */
    struct timeval timestamp;
    /* 归一化后的 CLOCK_MONOTONIC 时间，供音视频同步和编码 PTS 使用。 */
    int64_t monotonic_timestamp_us;
} video_frame_t;

/*
 * frame_queue_t
 * 线程安全帧队列的不透明类型。
 *
 * 内部是固定容量环形队列；生产速度快于消费速度时会丢弃最旧帧，
 * 保留最新帧，适合实时预览/编码链路降低延迟。
 */
typedef struct frame_queue frame_queue_t;

/* 创建固定容量帧队列，成功后通过 out_queue 返回。 */
int frame_queue_create(frame_queue_t **out_queue, int capacity);

/* 释放队列及队列中尚未被消费的帧。 */
void frame_queue_destroy(frame_queue_t *queue);

/*
 * frame_queue_push 会接管 frame->data 的所有权。
 * push 成功后，调用者不要再 free(frame->data)。
 * 如果队列已满，会丢弃最旧帧，保留最新帧，避免实时预览延迟越来越大。
 */
int frame_queue_push(frame_queue_t *queue, video_frame_t *frame);

/*
 * timeout_ms < 0 表示一直等待。
 * 返回：
 *   FRAME_QUEUE_OK       成功取到一帧，调用者用完后要 video_frame_free(&frame)
 *   FRAME_QUEUE_TIMEOUT  超时，没有取到帧
 *   FRAME_QUEUE_STOPPED  队列已经停止，并且没有剩余帧
 */
int frame_queue_pop_timeout(frame_queue_t *queue, video_frame_t *out_frame, int timeout_ms);

/* 标记队列停止，并唤醒所有正在等待 frame_queue_pop_timeout 的线程。 */
void frame_queue_stop(frame_queue_t *queue);

/* 释放 video_frame_t 持有的数据内存，并把结构体清零。 */
void video_frame_free(video_frame_t *frame);

/* 返回当前队列中等待消费的帧数。 */
int frame_queue_size(frame_queue_t *queue);

/* 返回因为队列满而被丢弃的累计帧数。 */
unsigned long frame_queue_dropped_count(frame_queue_t *queue);

#endif
