#ifndef AUDIO_CAPTURE_H
#define AUDIO_CAPTURE_H

#include "audio/fdk_aac_encoder.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>

#define AUDIO_CAPTURE_DEVICE_MAX 128
#define AUDIO_CAPTURE_ERROR_MAX 128

typedef int (*audio_capture_packet_fn)(void *opaque, const void *data,
                                       size_t size, int64_t pts_us,
                                       uint32_t duration_samples);

typedef struct audio_capture_config {
    const char *device;
    int sample_rate;
    int channels;
    int bitrate;
    audio_capture_packet_fn packet_callback;
    void *packet_opaque;
} audio_capture_config_t;

typedef struct audio_capture_snapshot {
    int enabled;
    int connected;
    int capturing;
    int sample_rate;
    int channels;
    int bitrate;
    uint32_t frame_length;
    unsigned long pcm_frames;
    unsigned long aac_packets;
    unsigned long aac_bytes;
    unsigned long xruns;
    unsigned long read_errors;
    unsigned long encode_errors;
    char device[AUDIO_CAPTURE_DEVICE_MAX];
    char last_error[AUDIO_CAPTURE_ERROR_MAX];
} audio_capture_snapshot_t;

typedef struct audio_capture {
    pthread_mutex_t mutex;
    pthread_t thread;
    atomic_int running;
    int initialized;
    int thread_started;
    int connected;
    void *pcm_handle;
    char device[AUDIO_CAPTURE_DEVICE_MAX];
    int sample_rate;
    int channels;
    int bitrate;
    unsigned long pcm_frames;
    unsigned long aac_packets;
    unsigned long aac_bytes;
    unsigned long xruns;
    unsigned long read_errors;
    unsigned long encode_errors;
    char last_error[AUDIO_CAPTURE_ERROR_MAX];
    audio_capture_packet_fn packet_callback;
    void *packet_opaque;
    fdk_aac_encoder_t encoder;
} audio_capture_t;

int audio_capture_init(audio_capture_t *capture,
                       const audio_capture_config_t *config);
int audio_capture_start(audio_capture_t *capture);
int audio_capture_stop(audio_capture_t *capture);
void audio_capture_deinit(audio_capture_t *capture);
void audio_capture_snapshot(audio_capture_t *capture,
                            audio_capture_snapshot_t *snapshot);
int audio_capture_is_running(audio_capture_t *capture);

const uint8_t *audio_capture_decoder_config(const audio_capture_t *capture,
                                            size_t *size);
uint32_t audio_capture_frame_length(const audio_capture_t *capture);

#endif
