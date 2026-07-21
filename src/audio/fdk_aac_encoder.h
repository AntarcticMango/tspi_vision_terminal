#ifndef FDK_AAC_ENCODER_H
#define FDK_AAC_ENCODER_H

#include <stddef.h>
#include <stdint.h>

#define FDK_AAC_DECODER_CONFIG_MAX 64

typedef struct fdk_aac_encoder_config {
    int sample_rate;
    int channels;
    int bitrate;
} fdk_aac_encoder_config_t;

typedef struct fdk_aac_encoder {
    void *handle;
    fdk_aac_encoder_config_t config;
    uint32_t frame_length;
    uint32_t max_output_bytes;
    int encoder_delay;
    int64_t next_output_sample;
    uint8_t decoder_config[FDK_AAC_DECODER_CONFIG_MAX];
    size_t decoder_config_size;
} fdk_aac_encoder_t;

int fdk_aac_encoder_init(fdk_aac_encoder_t *encoder,
                         const fdk_aac_encoder_config_t *config);
void fdk_aac_encoder_deinit(fdk_aac_encoder_t *encoder);

/* frames 必须等于 frame_length；packet buffer 至少 max_output_bytes。 */
int fdk_aac_encoder_encode(fdk_aac_encoder_t *encoder,
                           const int16_t *pcm, uint32_t frames,
                           uint8_t *packet, size_t packet_capacity,
                           size_t *packet_size, int64_t *start_sample);

/* 输入结束后反复调用；返回 1 表示还有一包，0 表示排空，负值表示错误。 */
int fdk_aac_encoder_flush(fdk_aac_encoder_t *encoder,
                          uint8_t *packet, size_t packet_capacity,
                          size_t *packet_size, int64_t *start_sample);

#endif
