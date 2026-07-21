#ifndef APP_STATS_H
#define APP_STATS_H

#include <pthread.h>

#define APP_STATS_PATH_MAX 512

/*
 * HTTP 和其他观察者读取的只读统计快照。
 * 字段按 JSON 的 capture/queue/encode/rtsp/rtp 结构分组输出。
 */
typedef struct app_stats_snapshot {
    double uptime_seconds;
    unsigned long capture_frames;
    unsigned long capture_bytes;
    int queue_depth;
    unsigned long queue_dropped;
    int encode_enabled;
    unsigned long encode_frames_in;
    unsigned long encode_packets_out;
    unsigned long encode_errors;
    int rtsp_enabled;
    unsigned long rtp_packets_sent;
    unsigned long audio_rtp_packets_sent;
    unsigned long audio_rtp_bytes_sent;
    unsigned long audio_rtp_dropped;
    unsigned long control_idr_requests;
    unsigned long control_restart_requests;
    int recording_active;
    unsigned long recording_bytes;
    unsigned long recording_packets;
    unsigned long recording_dropped;
    unsigned long recording_files;
    unsigned long recording_write_errors;
    int recording_waiting_for_idr;
    int recording_segment_duration_seconds;
    char recording_directory[APP_STATS_PATH_MAX];
    char recording_path[APP_STATS_PATH_MAX];
    int audio_enabled;
    int audio_connected;
    int audio_capturing;
    int audio_sample_rate;
    int audio_channels;
    int audio_bitrate;
    unsigned long audio_pcm_frames;
    unsigned long audio_aac_packets;
    unsigned long audio_aac_bytes;
    unsigned long audio_xruns;
    unsigned long audio_read_errors;
    unsigned long audio_encode_errors;
    char audio_device[128];
    char audio_last_error[128];
    int preview_enabled;
    unsigned long preview_frames;
    unsigned long preview_errors;
    int preview_width;
    int preview_height;
    long preview_age_ms;
} app_stats_snapshot_t;

/*
 * 统一统计对象。
 * 主媒体线程负责更新，HTTP 线程负责读取；mutex 保证一次快照内字段一致。
 */
typedef struct app_stats {
    pthread_mutex_t mutex;
    double start_monotonic;
    double preview_last_monotonic;
    app_stats_snapshot_t values;
} app_stats_t;

/* 初始化互斥锁并记录单调时钟起点。 */
int app_stats_init(app_stats_t *stats);
/* 销毁互斥锁；调用前必须保证 HTTP 等读取线程已经停止。 */
void app_stats_deinit(app_stats_t *stats);
/* 设置编码和 RTSP 功能的运行期启用状态。 */
void app_stats_set_outputs(app_stats_t *stats, int encode_enabled, int rtsp_enabled);
/* 由媒体主线程批量提交同一时刻的采集、队列、编码和 RTP 统计。 */
void app_stats_update_pipeline(app_stats_t *stats,
                               unsigned long capture_frames,
                               unsigned long capture_bytes,
                               int queue_depth,
                               unsigned long queue_dropped,
                               unsigned long encode_frames_in,
                               unsigned long encode_packets_out,
                               unsigned long encode_errors,
                               unsigned long rtp_packets_sent);
/* 更新音频 RTP 包数、字节数和丢包数。 */
void app_stats_update_audio_rtp(app_stats_t *stats,
                                unsigned long packets_sent,
                                unsigned long bytes_sent,
                                unsigned long dropped);
/* 记录一次已接受的 HTTP IDR 命令，并返回递增后的累计值。 */
unsigned long app_stats_record_idr_request(app_stats_t *stats);
/* 记录一次已接受的重启推流请求，并返回累计值。 */
unsigned long app_stats_record_restart_request(app_stats_t *stats);
/* 更新分段 MP4 录像线程的状态、片段配置和累计计数。 */
void app_stats_update_recording(app_stats_t *stats,
                                int active,
                                unsigned long bytes,
                                unsigned long packets,
                                unsigned long dropped,
                                unsigned long files,
                                unsigned long write_errors,
                                int waiting_for_idr,
                                int segment_duration_seconds,
                                const char *directory,
                                const char *path);
void app_stats_update_audio(app_stats_t *stats,
                            int enabled, int connected, int capturing,
                            int sample_rate, int channels, int bitrate,
                            unsigned long pcm_frames,
                            unsigned long aac_packets,
                            unsigned long aac_bytes,
                            unsigned long xruns,
                            unsigned long read_errors,
                            unsigned long encode_errors,
                            const char *device,
                            const char *last_error);
/* 更新 JPEG 预览状态；快照时 age_ms 会继续随单调时钟增长。 */
void app_stats_update_preview(app_stats_t *stats,
                              int enabled,
                              unsigned long frames,
                              unsigned long errors,
                              int width,
                              int height,
                              long age_ms);
/* 在锁内复制全部字段，并根据单调时钟计算当前 uptime。 */
void app_stats_snapshot(app_stats_t *stats, app_stats_snapshot_t *snapshot);

#endif
