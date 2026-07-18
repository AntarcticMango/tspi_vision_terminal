#ifndef H264_RECORDER_H
#define H264_RECORDER_H

#include <pthread.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#define H264_RECORDER_PATH_MAX 512
#define H264_RECORDER_QUEUE_CAPACITY 64

typedef struct h264_record_packet {
    uint8_t *data;
    size_t size;
} h264_record_packet_t;

typedef struct h264_recorder_snapshot {
    int active;
    unsigned long bytes_written;
    unsigned long packets_written;
    unsigned long packets_dropped;
    unsigned long files_completed;
    char current_path[H264_RECORDER_PATH_MAX];
} h264_recorder_snapshot_t;

/*
 * 裸 H.264 异步录像器。编码线程只复制 packet 到有界队列，文件写入由独立线程完成，
 * 从而避免 eMMC/SD 卡抖动阻塞实时编码和 RTSP 推流。
 */
typedef struct h264_recorder {
    pthread_mutex_t mutex;
    pthread_cond_t not_empty;
    pthread_cond_t drained;
    pthread_t thread;
    int initialized;
    int stopping;
    int active;
    int writer_busy;
    FILE *file;
    char directory[H264_RECORDER_PATH_MAX];
    char current_path[H264_RECORDER_PATH_MAX];
    char temporary_path[H264_RECORDER_PATH_MAX];
    h264_record_packet_t queue[H264_RECORDER_QUEUE_CAPACITY];
    int head;
    int tail;
    int count;
    unsigned long bytes_written;
    unsigned long packets_written;
    unsigned long packets_dropped;
    unsigned long files_completed;
} h264_recorder_t;

int h264_recorder_init(h264_recorder_t *recorder, const char *directory);
void h264_recorder_deinit(h264_recorder_t *recorder);
int h264_recorder_start(h264_recorder_t *recorder);
int h264_recorder_stop(h264_recorder_t *recorder);
int h264_recorder_push(h264_recorder_t *recorder, const void *data, size_t size);
int h264_recorder_is_active(h264_recorder_t *recorder);
void h264_recorder_snapshot(h264_recorder_t *recorder,
                            h264_recorder_snapshot_t *snapshot);

#endif
