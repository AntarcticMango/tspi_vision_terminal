#ifndef JPEG_PREVIEW_H
#define JPEG_PREVIEW_H

#include "preview/preview_frame_store.h"

#include <pthread.h>
#include <stddef.h>
#include <stdint.h>

typedef struct jpeg_preview_config {
    int source_width;
    int source_height;
    int max_width;
    int max_height;
    int fps;
    int quality;
    preview_frame_store_t *frame_store;
} jpeg_preview_config_t;

typedef struct jpeg_preview_snapshot {
    int enabled;
    unsigned long frames;
    unsigned long errors;
    int width;
    int height;
    long age_ms;
} jpeg_preview_snapshot_t;

typedef struct jpeg_preview {
    preview_frame_store_t *frame_store;
    pthread_t thread;
    pthread_mutex_t mutex;
    int initialized;
    int output_width;
    int output_height;
    int quality;
    double submit_interval;
    double last_submit;
    uint8_t *latest_jpeg;
    size_t latest_jpeg_size;
    double latest_monotonic;
    unsigned long frames;
    unsigned long errors;
} jpeg_preview_t;

int jpeg_preview_init(jpeg_preview_t *preview,
                      const jpeg_preview_config_t *config);
void jpeg_preview_deinit(jpeg_preview_t *preview);
int jpeg_preview_submit(jpeg_preview_t *preview,
                        const video_frame_t *frame);
int jpeg_preview_copy_snapshot(jpeg_preview_t *preview,
                               uint8_t **data,
                               size_t *size,
                               jpeg_preview_snapshot_t *snapshot);
void jpeg_preview_get_stats(jpeg_preview_t *preview,
                            jpeg_preview_snapshot_t *snapshot);

#endif
