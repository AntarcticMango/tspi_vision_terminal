#include "preview/preview_frame_store.h"

#include <stdlib.h>
#include <string.h>

int preview_frame_store_init(preview_frame_store_t *store)
{
    if (!store) return -1;
    memset(store, 0, sizeof(*store));
    if (pthread_mutex_init(&store->mutex, NULL) != 0) return -1;
    if (pthread_cond_init(&store->available, NULL) != 0) {
        pthread_mutex_destroy(&store->mutex);
        return -1;
    }
    store->initialized = 1;
    return 0;
}

int preview_frame_store_publish(preview_frame_store_t *store,
                                const video_frame_t *frame)
{
    video_frame_t copy;
    if (!store || !store->initialized || !frame || !frame->data || frame->size == 0) return -1;
    copy = *frame;
    copy.data = malloc(frame->size);
    if (!copy.data) return -1;
    memcpy(copy.data, frame->data, frame->size);

    pthread_mutex_lock(&store->mutex);
    if (store->stopped) {
        pthread_mutex_unlock(&store->mutex);
        video_frame_free(&copy);
        return -1;
    }
    if (store->has_frame) video_frame_free(&store->latest);
    store->latest = copy;
    store->has_frame = 1;
    pthread_cond_signal(&store->available);
    pthread_mutex_unlock(&store->mutex);
    return 0;
}

int preview_frame_store_take(preview_frame_store_t *store,
                             video_frame_t *frame)
{
    if (!store || !store->initialized || !frame) return -1;
    memset(frame, 0, sizeof(*frame));
    pthread_mutex_lock(&store->mutex);
    while (!store->has_frame && !store->stopped) {
        pthread_cond_wait(&store->available, &store->mutex);
    }
    if (!store->has_frame && store->stopped) {
        pthread_mutex_unlock(&store->mutex);
        return -1;
    }
    *frame = store->latest;
    memset(&store->latest, 0, sizeof(store->latest));
    store->has_frame = 0;
    pthread_mutex_unlock(&store->mutex);
    return 0;
}

void preview_frame_store_stop(preview_frame_store_t *store)
{
    if (!store || !store->initialized) return;
    pthread_mutex_lock(&store->mutex);
    store->stopped = 1;
    pthread_cond_broadcast(&store->available);
    pthread_mutex_unlock(&store->mutex);
}

void preview_frame_store_deinit(preview_frame_store_t *store)
{
    if (!store || !store->initialized) return;
    preview_frame_store_stop(store);
    pthread_mutex_lock(&store->mutex);
    video_frame_free(&store->latest);
    store->has_frame = 0;
    pthread_mutex_unlock(&store->mutex);
    pthread_cond_destroy(&store->available);
    pthread_mutex_destroy(&store->mutex);
    store->initialized = 0;
}
