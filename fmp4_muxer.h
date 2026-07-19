#ifndef FMP4_MUXER_H
#define FMP4_MUXER_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#define FMP4_PARAMETER_SET_MAX 2048

typedef struct fmp4_parameter_sets {
    uint8_t sps[FMP4_PARAMETER_SET_MAX];
    size_t sps_size;
    uint8_t pps[FMP4_PARAMETER_SET_MAX];
    size_t pps_size;
} fmp4_parameter_sets_t;

typedef struct fmp4_muxer {
    FILE *file;
    int fps;
    uint32_t sample_duration;
    uint32_t fragment_sequence;
    uint64_t decode_time;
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

/* 将一个 Annex-B access unit 写成独立 fragment；仅含参数集时返回 1。 */
int fmp4_muxer_write_annexb_sample(fmp4_muxer_t *muxer,
                                   const void *data, size_t size,
                                   int keyframe);
int fmp4_muxer_flush(fmp4_muxer_t *muxer);
int fmp4_muxer_close(fmp4_muxer_t *muxer);

#endif
