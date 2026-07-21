#ifndef FMP4_MUXER_H
#define FMP4_MUXER_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#define FMP4_PARAMETER_SET_MAX 2048
#define FMP4_AUDIO_CONFIG_MAX 64
#define FMP4_VIDEO_TIMESCALE 90000U

typedef struct fmp4_parameter_sets {
    uint8_t sps[FMP4_PARAMETER_SET_MAX];
    size_t sps_size;
    uint8_t pps[FMP4_PARAMETER_SET_MAX];
    size_t pps_size;
} fmp4_parameter_sets_t;

typedef struct fmp4_audio_config {
    int enabled;
    int sample_rate;
    int channels;
    int bitrate;
    uint32_t frame_length;
    uint8_t decoder_config[FMP4_AUDIO_CONFIG_MAX];
    size_t decoder_config_size;
} fmp4_audio_config_t;

typedef struct fmp4_muxer_config {
    int width;
    int height;
    int fps;
    int64_t timeline_origin_us;
    const fmp4_parameter_sets_t *parameter_sets;
    const fmp4_audio_config_t *audio;
} fmp4_muxer_config_t;

typedef struct fmp4_muxer {
    FILE *file;
    int fps;
    uint32_t video_sample_duration;
    uint32_t fragment_sequence;
    uint64_t video_decode_time;
    uint64_t audio_decode_time;
    int64_t timeline_origin_us;
    int audio_enabled;
    uint32_t audio_sample_rate;
    uint32_t audio_frame_length;
    uint64_t bytes_written;
} fmp4_muxer_t;

/* 从 Annex-B packet 中更新 SPS/PPS，并报告其中是否包含 IDR NAL。 */
int fmp4_parameter_sets_update(fmp4_parameter_sets_t *sets,
                               const void *data, size_t size,
                               int *contains_idr);
int fmp4_parameter_sets_ready(const fmp4_parameter_sets_t *sets);

/* 创建包含 ftyp/moov/mvex 的 fragmented MP4 初始化段。 */
int fmp4_muxer_open(fmp4_muxer_t *muxer, const char *path,
                    int width, int height, int fps,
                    const fmp4_parameter_sets_t *sets);
/* 创建可选 AAC 音轨的双轨 fragmented MP4。 */
int fmp4_muxer_open_av(fmp4_muxer_t *muxer, const char *path,
                       const fmp4_muxer_config_t *config);

/* 将一个 Annex-B access unit 写成独立 fragment；仅含参数集时返回 1。 */
int fmp4_muxer_write_annexb_sample(fmp4_muxer_t *muxer,
                                   const void *data, size_t size,
                                   int keyframe);
/* pts_us 使用与 open_av.timeline_origin_us 相同的单调时钟时间域。 */
int fmp4_muxer_write_annexb_sample_timed(fmp4_muxer_t *muxer,
                                         const void *data, size_t size,
                                         int keyframe, int64_t pts_us);
/* AAC 必须是 raw access unit，不包含 ADTS；duration_samples 通常为 1024。 */
int fmp4_muxer_write_aac_sample(fmp4_muxer_t *muxer,
                                const void *data, size_t size,
                                int64_t pts_us, uint32_t duration_samples);
int fmp4_muxer_flush(fmp4_muxer_t *muxer);
int fmp4_muxer_close(fmp4_muxer_t *muxer);

#endif
