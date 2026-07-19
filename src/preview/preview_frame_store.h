#ifndef PREVIEW_FRAME_STORE_H
#define PREVIEW_FRAME_STORE_H

#include "capture/frame_queue.h"

#include <pthread.h>

/* 容量为 1 的最新帧存储；新帧覆盖尚未处理的旧帧，防止预览积压影响实时链路。 */
typedef struct preview_frame_store {
    pthread_mutex_t mutex;
    pthread_cond_t available;
    video_frame_t latest;
    int has_frame;
    int stopped;
    int initialized;
} preview_frame_store_t;

int preview_frame_store_init(preview_frame_store_t *store);
void preview_frame_store_stop(preview_frame_store_t *store);
void preview_frame_store_deinit(preview_frame_store_t *store);
int preview_frame_store_publish(preview_frame_store_t *store,
                                const video_frame_t *frame);
int preview_frame_store_take(preview_frame_store_t *store,
                             video_frame_t *frame);

#endif
