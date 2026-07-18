#include "jpeg_preview.h"

#include <stdio.h>
#include <jpeglib.h>
#include <linux/videodev2.h>
#include <setjmp.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

typedef struct preview_jpeg_error {
    struct jpeg_error_mgr base;
    jmp_buf jump;
} preview_jpeg_error_t;

static double monotonic_seconds(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1000000000.0;
}

static unsigned char clamp_color(int value)
{
    if (value < 0) return 0;
    if (value > 255) return 255;
    return (unsigned char)value;
}

static void jpeg_error_exit(j_common_ptr cinfo)
{
    preview_jpeg_error_t *error = (preview_jpeg_error_t *)cinfo->err;
    longjmp(error->jump, 1);
}

static int nv12_to_scaled_rgb(const video_frame_t *frame,
                              uint8_t *rgb,
                              int output_width,
                              int output_height)
{
    int source_width = frame->width;
    int source_height = frame->height;
    size_t y_stride = frame->plane_strides[0] ? frame->plane_strides[0] : (size_t)source_width;
    size_t uv_stride;
    size_t uv_offset;
    const uint8_t *y_plane = frame->data;
    const uint8_t *uv_plane;

    if (frame->pixelformat != V4L2_PIX_FMT_NV12 || source_width <= 0 || source_height <= 0 ||
        (source_width & 1) || (source_height & 1)) return -1;
    if (frame->num_planes >= 2) {
        uv_offset = frame->plane_offsets[1];
        uv_stride = frame->plane_strides[1] ? frame->plane_strides[1] : (size_t)source_width;
    } else {
        uv_offset = y_stride * (size_t)source_height;
        uv_stride = y_stride;
    }
    if (y_stride < (size_t)source_width || uv_stride < (size_t)source_width ||
        y_stride * (size_t)source_height > frame->size || uv_offset >= frame->size ||
        uv_offset + uv_stride * (size_t)(source_height / 2) > frame->size) return -1;
    uv_plane = frame->data + uv_offset;

    for (int y = 0; y < output_height; y++) {
        int source_y = y * source_height / output_height;
        uint8_t *row = rgb + (size_t)y * (size_t)output_width * 3;
        for (int x = 0; x < output_width; x++) {
            int source_x = x * source_width / output_width;
            int yy = y_plane[(size_t)source_y * y_stride + (size_t)source_x];
            size_t uv_index = (size_t)(source_y / 2) * uv_stride + (size_t)(source_x & ~1);
            int u = uv_plane[uv_index] - 128;
            int v = uv_plane[uv_index + 1] - 128;
            int c = yy - 16;
            if (c < 0) c = 0;
            row[x * 3] = clamp_color((298 * c + 409 * v + 128) >> 8);
            row[x * 3 + 1] = clamp_color((298 * c - 100 * u - 208 * v + 128) >> 8);
            row[x * 3 + 2] = clamp_color((298 * c + 516 * u + 128) >> 8);
        }
    }
    return 0;
}

static int encode_rgb_jpeg(const uint8_t *rgb, int width, int height, int quality,
                           uint8_t **output, size_t *output_size)
{
    struct jpeg_compress_struct cinfo;
    preview_jpeg_error_t error;
    unsigned char *memory = NULL;
    unsigned long memory_size = 0;

    memset(&cinfo, 0, sizeof(cinfo));
    cinfo.err = jpeg_std_error(&error.base);
    error.base.error_exit = jpeg_error_exit;
    if (setjmp(error.jump)) {
        jpeg_destroy_compress(&cinfo);
        free(memory);
        return -1;
    }
    jpeg_create_compress(&cinfo);
    jpeg_mem_dest(&cinfo, &memory, &memory_size);
    cinfo.image_width = (JDIMENSION)width;
    cinfo.image_height = (JDIMENSION)height;
    cinfo.input_components = 3;
    cinfo.in_color_space = JCS_RGB;
    jpeg_set_defaults(&cinfo);
    jpeg_set_quality(&cinfo, quality, TRUE);
    jpeg_start_compress(&cinfo, TRUE);
    while (cinfo.next_scanline < cinfo.image_height) {
        JSAMPROW row = (JSAMPROW)(rgb + (size_t)cinfo.next_scanline * (size_t)width * 3);
        jpeg_write_scanlines(&cinfo, &row, 1);
    }
    jpeg_finish_compress(&cinfo);
    jpeg_destroy_compress(&cinfo);
    *output = memory;
    *output_size = (size_t)memory_size;
    return 0;
}

static void record_error(jpeg_preview_t *preview)
{
    pthread_mutex_lock(&preview->mutex);
    preview->errors++;
    pthread_mutex_unlock(&preview->mutex);
}

static void *jpeg_preview_thread(void *opaque)
{
    jpeg_preview_t *preview = opaque;
    video_frame_t frame;

    while (preview_frame_store_take(preview->frame_store, &frame) == 0) {
        size_t rgb_size = (size_t)preview->output_width * (size_t)preview->output_height * 3;
        uint8_t *rgb = malloc(rgb_size);
        uint8_t *jpeg = NULL;
        size_t jpeg_size = 0;

        if (!rgb || nv12_to_scaled_rgb(&frame, rgb, preview->output_width,
                                        preview->output_height) < 0 ||
            encode_rgb_jpeg(rgb, preview->output_width, preview->output_height,
                            preview->quality, &jpeg, &jpeg_size) < 0) {
            record_error(preview);
            free(rgb);
            free(jpeg);
            video_frame_free(&frame);
            continue;
        }
        free(rgb);
        video_frame_free(&frame);

        pthread_mutex_lock(&preview->mutex);
        free(preview->latest_jpeg);
        preview->latest_jpeg = jpeg;
        preview->latest_jpeg_size = jpeg_size;
        preview->latest_monotonic = monotonic_seconds();
        preview->frames++;
        pthread_mutex_unlock(&preview->mutex);
    }
    return NULL;
}

static void calculate_output_size(const jpeg_preview_config_t *config,
                                  int *width, int *height)
{
    double scale_width = (double)config->max_width / (double)config->source_width;
    double scale_height = (double)config->max_height / (double)config->source_height;
    double scale = scale_width < scale_height ? scale_width : scale_height;
    if (scale > 1.0) scale = 1.0;
    *width = (int)((double)config->source_width * scale) & ~1;
    *height = (int)((double)config->source_height * scale) & ~1;
    if (*width < 2) *width = 2;
    if (*height < 2) *height = 2;
}

int jpeg_preview_init(jpeg_preview_t *preview,
                      const jpeg_preview_config_t *config)
{
    if (!preview || !config || !config->frame_store ||
        config->source_width <= 0 || config->source_height <= 0 ||
        config->max_width <= 0 || config->max_height <= 0) return -1;
    memset(preview, 0, sizeof(*preview));
    preview->frame_store = config->frame_store;
    preview->quality = config->quality > 0 ? config->quality : 75;
    if (preview->quality > 95) preview->quality = 95;
    preview->submit_interval = 1.0 / (double)(config->fps > 0 ? config->fps : 2);
    calculate_output_size(config, &preview->output_width, &preview->output_height);
    if (pthread_mutex_init(&preview->mutex, NULL) != 0) return -1;
    if (pthread_create(&preview->thread, NULL, jpeg_preview_thread, preview) != 0) {
        pthread_mutex_destroy(&preview->mutex);
        return -1;
    }
    preview->initialized = 1;
    return 0;
}

int jpeg_preview_submit(jpeg_preview_t *preview,
                        const video_frame_t *frame)
{
    double now;
    if (!preview || !preview->initialized || !frame) return -1;
    now = monotonic_seconds();
    if (preview->last_submit > 0.0 && now - preview->last_submit < preview->submit_interval) return 0;
    preview->last_submit = now;
    if (preview_frame_store_publish(preview->frame_store, frame) < 0) {
        record_error(preview);
        return -1;
    }
    return 0;
}

void jpeg_preview_get_stats(jpeg_preview_t *preview,
                            jpeg_preview_snapshot_t *snapshot)
{
    if (!snapshot) return;
    memset(snapshot, 0, sizeof(*snapshot));
    if (!preview || !preview->initialized) return;
    pthread_mutex_lock(&preview->mutex);
    snapshot->enabled = 1;
    snapshot->frames = preview->frames;
    snapshot->errors = preview->errors;
    snapshot->width = preview->output_width;
    snapshot->height = preview->output_height;
    snapshot->age_ms = preview->latest_monotonic > 0.0
                           ? (long)((monotonic_seconds() - preview->latest_monotonic) * 1000.0)
                           : -1;
    pthread_mutex_unlock(&preview->mutex);
}

int jpeg_preview_copy_snapshot(jpeg_preview_t *preview,
                               uint8_t **data,
                               size_t *size,
                               jpeg_preview_snapshot_t *snapshot)
{
    uint8_t *copy;
    if (!preview || !preview->initialized || !data || !size) return -1;
    *data = NULL;
    *size = 0;
    pthread_mutex_lock(&preview->mutex);
    if (!preview->latest_jpeg || preview->latest_jpeg_size == 0) {
        pthread_mutex_unlock(&preview->mutex);
        return -1;
    }
    copy = malloc(preview->latest_jpeg_size);
    if (!copy) {
        pthread_mutex_unlock(&preview->mutex);
        return -1;
    }
    memcpy(copy, preview->latest_jpeg, preview->latest_jpeg_size);
    *data = copy;
    *size = preview->latest_jpeg_size;
    if (snapshot) {
        snapshot->enabled = 1;
        snapshot->frames = preview->frames;
        snapshot->errors = preview->errors;
        snapshot->width = preview->output_width;
        snapshot->height = preview->output_height;
        snapshot->age_ms = preview->latest_monotonic > 0.0
                               ? (long)((monotonic_seconds() - preview->latest_monotonic) * 1000.0)
                               : -1;
    }
    pthread_mutex_unlock(&preview->mutex);
    return 0;
}

void jpeg_preview_deinit(jpeg_preview_t *preview)
{
    if (!preview || !preview->initialized) return;
    preview_frame_store_stop(preview->frame_store);
    pthread_join(preview->thread, NULL);
    pthread_mutex_lock(&preview->mutex);
    free(preview->latest_jpeg);
    preview->latest_jpeg = NULL;
    preview->latest_jpeg_size = 0;
    pthread_mutex_unlock(&preview->mutex);
    pthread_mutex_destroy(&preview->mutex);
    preview->initialized = 0;
}
