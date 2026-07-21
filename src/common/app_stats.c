#include "common/app_stats.h"
#include "common/utils.h"

#include <stdio.h>
#include <string.h>
#include <time.h>


/* 初始化空统计对象，并把当前单调时间保存为 uptime 起点。 */
int app_stats_init(app_stats_t *stats)
{
    if (!stats) {
        return -1;
    }
    memset(stats, 0, sizeof(*stats));
    if (pthread_mutex_init(&stats->mutex, NULL) != 0) {
        return -1;
    }
    stats->start_monotonic = monotonic_seconds();
    stats->values.preview_age_ms = -1;
    return 0;
}

/* 仅销毁同步资源；调用方负责先停止所有读写 stats 的线程。 */
void app_stats_deinit(app_stats_t *stats)
{
    if (stats) {
        pthread_mutex_destroy(&stats->mutex);
    }
}

/* 在锁内更新不会逐帧变化的输出模块启用状态。 */
void app_stats_set_outputs(app_stats_t *stats, int encode_enabled, int rtsp_enabled)
{
    pthread_mutex_lock(&stats->mutex);
    stats->values.encode_enabled = encode_enabled;
    stats->values.rtsp_enabled = rtsp_enabled;
    pthread_mutex_unlock(&stats->mutex);
}

/*
 * 批量更新流水线计数。
 * 相关字段在同一个临界区写入，使 HTTP /status 不会读到一半新、一半旧的数据。
 */
void app_stats_update_pipeline(app_stats_t *stats,
                               unsigned long capture_frames,
                               unsigned long capture_bytes,
                               int queue_depth,
                               unsigned long queue_dropped,
                               unsigned long encode_frames_in,
                               unsigned long encode_packets_out,
                               unsigned long encode_errors,
                               unsigned long rtp_packets_sent)
{
    pthread_mutex_lock(&stats->mutex);
    stats->values.capture_frames = capture_frames;
    stats->values.capture_bytes = capture_bytes;
    stats->values.queue_depth = queue_depth;
    stats->values.queue_dropped = queue_dropped;
    stats->values.encode_frames_in = encode_frames_in;
    stats->values.encode_packets_out = encode_packets_out;
    stats->values.encode_errors = encode_errors;
    stats->values.rtp_packets_sent = rtp_packets_sent;
    pthread_mutex_unlock(&stats->mutex);
}

void app_stats_update_audio_rtp(app_stats_t *stats,
                                unsigned long packets_sent,
                                unsigned long bytes_sent,
                                unsigned long dropped)
{
    pthread_mutex_lock(&stats->mutex);
    stats->values.audio_rtp_packets_sent = packets_sent;
    stats->values.audio_rtp_bytes_sent = bytes_sent;
    stats->values.audio_rtp_dropped = dropped;
    pthread_mutex_unlock(&stats->mutex);
}

/* 只有 IDR 回调成功后才累计控制请求，因此该值代表已接受请求数。 */
unsigned long app_stats_record_idr_request(app_stats_t *stats)
{
    unsigned long count;
    pthread_mutex_lock(&stats->mutex);
    count = ++stats->values.control_idr_requests;
    pthread_mutex_unlock(&stats->mutex);
    return count;
}

unsigned long app_stats_record_restart_request(app_stats_t *stats)
{
    unsigned long count;
    pthread_mutex_lock(&stats->mutex);
    count = ++stats->values.control_restart_requests;
    pthread_mutex_unlock(&stats->mutex);
    return count;
}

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
                                const char *path)
{
    pthread_mutex_lock(&stats->mutex);
    stats->values.recording_active = active;
    stats->values.recording_bytes = bytes;
    stats->values.recording_packets = packets;
    stats->values.recording_dropped = dropped;
    stats->values.recording_files = files;
    stats->values.recording_write_errors = write_errors;
    stats->values.recording_waiting_for_idr = waiting_for_idr;
    stats->values.recording_segment_duration_seconds =
        segment_duration_seconds;
    snprintf(stats->values.recording_directory,
             sizeof(stats->values.recording_directory),
             "%s", directory ? directory : "");
    snprintf(stats->values.recording_path, sizeof(stats->values.recording_path),
             "%s", path ? path : "");
    pthread_mutex_unlock(&stats->mutex);
}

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
                            const char *last_error)
{
    pthread_mutex_lock(&stats->mutex);
    stats->values.audio_enabled = enabled;
    stats->values.audio_connected = connected;
    stats->values.audio_capturing = capturing;
    stats->values.audio_sample_rate = sample_rate;
    stats->values.audio_channels = channels;
    stats->values.audio_bitrate = bitrate;
    stats->values.audio_pcm_frames = pcm_frames;
    stats->values.audio_aac_packets = aac_packets;
    stats->values.audio_aac_bytes = aac_bytes;
    stats->values.audio_xruns = xruns;
    stats->values.audio_read_errors = read_errors;
    stats->values.audio_encode_errors = encode_errors;
    snprintf(stats->values.audio_device,
             sizeof(stats->values.audio_device), "%s", device ? device : "");
    snprintf(stats->values.audio_last_error,
             sizeof(stats->values.audio_last_error), "%s",
             last_error ? last_error : "");
    pthread_mutex_unlock(&stats->mutex);
}

void app_stats_update_preview(app_stats_t *stats,
                              int enabled,
                              unsigned long frames,
                              unsigned long errors,
                              int width,
                              int height,
                              long age_ms)
{
    pthread_mutex_lock(&stats->mutex);
    stats->values.preview_enabled = enabled;
    stats->values.preview_frames = frames;
    stats->values.preview_errors = errors;
    stats->values.preview_width = width;
    stats->values.preview_height = height;
    stats->values.preview_age_ms = age_ms;
    if (frames > 0 && age_ms >= 0) {
        stats->preview_last_monotonic = monotonic_seconds() - (double)age_ms / 1000.0;
    }
    pthread_mutex_unlock(&stats->mutex);
}

/* 复制锁保护的数据，并在同一临界区补充查询时刻的 uptime。 */
void app_stats_snapshot(app_stats_t *stats, app_stats_snapshot_t *snapshot)
{
    pthread_mutex_lock(&stats->mutex);
    *snapshot = stats->values;
    snapshot->uptime_seconds = monotonic_seconds() - stats->start_monotonic;
    if (stats->preview_last_monotonic > 0.0) {
        snapshot->preview_age_ms =
            (long)((monotonic_seconds() - stats->preview_last_monotonic) * 1000.0);
    }
    pthread_mutex_unlock(&stats->mutex);
}
