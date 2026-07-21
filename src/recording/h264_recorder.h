#ifndef H264_RECORDER_H
#define H264_RECORDER_H

#include <pthread.h>
#include <stddef.h>
#include <stdint.h>
#include <time.h>

#include "recording/fmp4_muxer.h"

#define H264_RECORDER_PATH_MAX 512
#define H264_RECORDER_QUEUE_CAPACITY 256
#define H264_RECORDER_BUSY (-2)
#define H264_RECORDER_SPACE_STOPPED (-3)
#define H264_RECORDER_STORAGE_LOST (-4)
#define H264_RECORDER_DEFAULT_SEGMENT_SECONDS 600

typedef int (*h264_recorder_storage_validator_fn)(const char *directory,
                                                  void *opaque);

typedef enum h264_recorder_full_policy {
    H264_RECORDER_FULL_STOP = 0,
    H264_RECORDER_FULL_DELETE_OLDEST = 1,
} h264_recorder_full_policy_t;

typedef struct h264_recorder_config {
    const char *directory;
    int width;
    int height;
    int fps;
    int segment_duration_seconds;
    const void *codec_extra_data;
    size_t codec_extra_data_size;
    /* 可选 AAC-LC 音轨；decoder_config 是 AudioSpecificConfig。 */
    fmp4_audio_config_t audio;
    /* 可选。开始、创建新分段及录像期间周期调用；负值会 fail closed。 */
    h264_recorder_storage_validator_fn storage_validator;
    void *storage_validator_opaque;
} h264_recorder_config_t;

typedef enum h264_record_media_type {
    H264_RECORD_MEDIA_VIDEO = 1,
    H264_RECORD_MEDIA_AUDIO = 2,
} h264_record_media_type_t;

typedef struct h264_record_packet {
    uint8_t *data;
    size_t size;
    h264_record_media_type_t media_type;
    int64_t pts_us;
    uint32_t duration_samples;
} h264_record_packet_t;

typedef struct h264_recorder_snapshot {
    int active;
    unsigned long bytes_written;
    unsigned long packets_written;
    unsigned long packets_dropped;
    unsigned long audio_packets_written;
    unsigned long files_completed;
    unsigned long write_errors;
    int waiting_for_idr;
    int segment_duration_seconds;
    int full_policy;
    uint64_t minimum_free_bytes;
    int stopped_by_space;
    char directory[H264_RECORDER_PATH_MAX];
    char current_path[H264_RECORDER_PATH_MAX];
} h264_recorder_snapshot_t;

/*
 * fragmented MP4 异步录像器。编码线程只复制 Annex-B access unit 到有界队列，
 * 文件封装和写入由独立线程完成，并在 IDR 边界自动分段。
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
    int width;
    int height;
    int fps;
    int segment_duration_seconds;
    int waiting_for_idr;
    int rotate_pending;
    int idr_request_pending;
    int write_failed;
    int full_policy;
    uint64_t minimum_free_bytes;
    time_t last_space_check;
    int stopped_by_space;
    int storage_policy_configured;
    h264_recorder_storage_validator_fn storage_validator;
    void *storage_validator_opaque;
    uint64_t segment_frames;
    int64_t segment_start_pts_us;
    unsigned long segment_sequence;
    fmp4_parameter_sets_t parameter_sets;
    fmp4_audio_config_t audio;
    fmp4_muxer_t muxer;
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
    unsigned long audio_packets_written;
    unsigned long files_completed;
    unsigned long write_errors;
} h264_recorder_t;

int h264_recorder_init(h264_recorder_t *recorder,
                       const h264_recorder_config_t *config);
void h264_recorder_deinit(h264_recorder_t *recorder);
int h264_recorder_start(h264_recorder_t *recorder);
int h264_recorder_stop(h264_recorder_t *recorder);
/* 仅允许在未录像时切换目录；录像中返回 H264_RECORDER_BUSY。 */
int h264_recorder_set_directory(h264_recorder_t *recorder,
                                const char *directory);
int h264_recorder_set_storage_policy(h264_recorder_t *recorder,
                                     int full_policy,
                                     uint64_t minimum_free_bytes);
int h264_recorder_push(h264_recorder_t *recorder, const void *data, size_t size);
/* 带单调时钟 PTS 的视频入口；pts_us < 0 时兼容旧的固定 FPS 时间轴。 */
int h264_recorder_push_video_timed(h264_recorder_t *recorder,
                                   const void *data, size_t size,
                                   int64_t pts_us);
/* AAC raw access unit 入口，不得包含 ADTS。 */
int h264_recorder_push_audio(h264_recorder_t *recorder,
                             const void *data, size_t size,
                             int64_t pts_us, uint32_t duration_samples);
/* 由媒体线程消费自动分段产生的 IDR 请求。 */
int h264_recorder_take_idr_request(h264_recorder_t *recorder);
int h264_recorder_is_active(h264_recorder_t *recorder);
void h264_recorder_snapshot(h264_recorder_t *recorder,
                            h264_recorder_snapshot_t *snapshot);

#endif
