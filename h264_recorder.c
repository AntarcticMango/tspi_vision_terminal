#include "h264_recorder.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static void free_packet(h264_record_packet_t *packet)
{
    free(packet->data);
    memset(packet, 0, sizeof(*packet));
}

static void *recorder_thread(void *opaque)
{
    h264_recorder_t *recorder = opaque;

    for (;;) {
        h264_record_packet_t packet;
        FILE *file;

        pthread_mutex_lock(&recorder->mutex);
        while (recorder->count == 0 && !recorder->stopping) {
            pthread_cond_wait(&recorder->not_empty, &recorder->mutex);
        }
        if (recorder->count == 0 && recorder->stopping) {
            pthread_mutex_unlock(&recorder->mutex);
            break;
        }

        packet = recorder->queue[recorder->head];
        memset(&recorder->queue[recorder->head], 0, sizeof(packet));
        recorder->head = (recorder->head + 1) % H264_RECORDER_QUEUE_CAPACITY;
        recorder->count--;
        recorder->writer_busy = 1;
        file = recorder->file;
        pthread_mutex_unlock(&recorder->mutex);

        if (file && fwrite(packet.data, 1, packet.size, file) == packet.size) {
            pthread_mutex_lock(&recorder->mutex);
            recorder->bytes_written += packet.size;
            recorder->packets_written++;
            pthread_mutex_unlock(&recorder->mutex);
        } else {
            pthread_mutex_lock(&recorder->mutex);
            recorder->packets_dropped++;
            pthread_mutex_unlock(&recorder->mutex);
        }
        free_packet(&packet);

        pthread_mutex_lock(&recorder->mutex);
        recorder->writer_busy = 0;
        if (recorder->count == 0) {
            pthread_cond_broadcast(&recorder->drained);
        }
        pthread_mutex_unlock(&recorder->mutex);
    }
    return NULL;
}

static int ensure_directory(const char *directory)
{
    struct stat st;
    if (mkdir(directory, 0755) == 0) return 0;
    if (errno != EEXIST || stat(directory, &st) < 0 || !S_ISDIR(st.st_mode)) return -1;
    return 0;
}

int h264_recorder_init(h264_recorder_t *recorder, const char *directory)
{
    if (!recorder || !directory || !directory[0] || strlen(directory) > 400) {
        return -1;
    }
    memset(recorder, 0, sizeof(*recorder));
    snprintf(recorder->directory, sizeof(recorder->directory), "%s", directory);
    if (pthread_mutex_init(&recorder->mutex, NULL) != 0) return -1;
    if (pthread_cond_init(&recorder->not_empty, NULL) != 0) {
        pthread_mutex_destroy(&recorder->mutex);
        return -1;
    }
    if (pthread_cond_init(&recorder->drained, NULL) != 0) {
        pthread_cond_destroy(&recorder->not_empty);
        pthread_mutex_destroy(&recorder->mutex);
        return -1;
    }
    if (pthread_create(&recorder->thread, NULL, recorder_thread, recorder) != 0) {
        pthread_cond_destroy(&recorder->drained);
        pthread_cond_destroy(&recorder->not_empty);
        pthread_mutex_destroy(&recorder->mutex);
        return -1;
    }
    recorder->initialized = 1;
    return 0;
}

int h264_recorder_start(h264_recorder_t *recorder)
{
    struct timespec ts;
    struct tm tm_value;
    char timestamp[32];
    FILE *file;

    if (!recorder || !recorder->initialized) return -1;
    if (ensure_directory(recorder->directory) < 0) return -1;
    clock_gettime(CLOCK_REALTIME, &ts);
    localtime_r(&ts.tv_sec, &tm_value);
    strftime(timestamp, sizeof(timestamp), "%Y%m%d_%H%M%S", &tm_value);

    pthread_mutex_lock(&recorder->mutex);
    if (recorder->active) {
        pthread_mutex_unlock(&recorder->mutex);
        return 0;
    }
    snprintf(recorder->current_path, sizeof(recorder->current_path),
             "%.400s/record_%.20s_%03u.h264", recorder->directory, timestamp,
             (unsigned int)(ts.tv_nsec / 1000000L));
    snprintf(recorder->temporary_path, sizeof(recorder->temporary_path),
             "%.500s.part", recorder->current_path);
    file = fopen(recorder->temporary_path, "wb");
    if (!file) {
        recorder->current_path[0] = '\0';
        recorder->temporary_path[0] = '\0';
        pthread_mutex_unlock(&recorder->mutex);
        return -1;
    }
    recorder->file = file;
    recorder->active = 1;
    pthread_mutex_unlock(&recorder->mutex);
    fprintf(stderr, "h264_recorder: started %s\n", recorder->current_path);
    return 0;
}

int h264_recorder_stop(h264_recorder_t *recorder)
{
    char current_path[H264_RECORDER_PATH_MAX];
    char temporary_path[H264_RECORDER_PATH_MAX];
    int rename_ret = 0;

    if (!recorder || !recorder->initialized) return -1;
    pthread_mutex_lock(&recorder->mutex);
    if (!recorder->active) {
        pthread_mutex_unlock(&recorder->mutex);
        return 0;
    }
    recorder->active = 0;
    while (recorder->count > 0 || recorder->writer_busy) {
        pthread_cond_wait(&recorder->drained, &recorder->mutex);
    }
    fflush(recorder->file);
    fclose(recorder->file);
    recorder->file = NULL;
    snprintf(current_path, sizeof(current_path), "%s", recorder->current_path);
    snprintf(temporary_path, sizeof(temporary_path), "%s", recorder->temporary_path);
    recorder->temporary_path[0] = '\0';
    pthread_mutex_unlock(&recorder->mutex);

    if (rename(temporary_path, current_path) < 0) rename_ret = -1;
    pthread_mutex_lock(&recorder->mutex);
    if (rename_ret == 0) recorder->files_completed++;
    pthread_mutex_unlock(&recorder->mutex);
    fprintf(stderr, "h264_recorder: stopped %s\n", current_path);
    return rename_ret;
}

int h264_recorder_push(h264_recorder_t *recorder, const void *data, size_t size)
{
    uint8_t *copy;
    if (!recorder || !data || size == 0 || !recorder->initialized) return -1;

    pthread_mutex_lock(&recorder->mutex);
    if (!recorder->active) {
        pthread_mutex_unlock(&recorder->mutex);
        return 0;
    }
    if (recorder->count == H264_RECORDER_QUEUE_CAPACITY) {
        recorder->packets_dropped++;
        pthread_mutex_unlock(&recorder->mutex);
        return -1;
    }
    copy = malloc(size);
    if (!copy) {
        recorder->packets_dropped++;
        pthread_mutex_unlock(&recorder->mutex);
        return -1;
    }
    memcpy(copy, data, size);
    recorder->queue[recorder->tail].data = copy;
    recorder->queue[recorder->tail].size = size;
    recorder->tail = (recorder->tail + 1) % H264_RECORDER_QUEUE_CAPACITY;
    recorder->count++;
    pthread_cond_signal(&recorder->not_empty);
    pthread_mutex_unlock(&recorder->mutex);
    return 0;
}

int h264_recorder_is_active(h264_recorder_t *recorder)
{
    int active;
    if (!recorder || !recorder->initialized) return 0;
    pthread_mutex_lock(&recorder->mutex);
    active = recorder->active;
    pthread_mutex_unlock(&recorder->mutex);
    return active;
}

void h264_recorder_snapshot(h264_recorder_t *recorder,
                            h264_recorder_snapshot_t *snapshot)
{
    if (!snapshot) return;
    memset(snapshot, 0, sizeof(*snapshot));
    if (!recorder || !recorder->initialized) return;
    pthread_mutex_lock(&recorder->mutex);
    snapshot->active = recorder->active;
    snapshot->bytes_written = recorder->bytes_written;
    snapshot->packets_written = recorder->packets_written;
    snapshot->packets_dropped = recorder->packets_dropped;
    snapshot->files_completed = recorder->files_completed;
    snprintf(snapshot->current_path, sizeof(snapshot->current_path), "%s", recorder->current_path);
    pthread_mutex_unlock(&recorder->mutex);
}

void h264_recorder_deinit(h264_recorder_t *recorder)
{
    if (!recorder || !recorder->initialized) return;
    h264_recorder_stop(recorder);
    pthread_mutex_lock(&recorder->mutex);
    recorder->stopping = 1;
    pthread_cond_broadcast(&recorder->not_empty);
    pthread_mutex_unlock(&recorder->mutex);
    pthread_join(recorder->thread, NULL);
    for (int i = 0; i < H264_RECORDER_QUEUE_CAPACITY; i++) {
        free_packet(&recorder->queue[i]);
    }
    pthread_cond_destroy(&recorder->drained);
    pthread_cond_destroy(&recorder->not_empty);
    pthread_mutex_destroy(&recorder->mutex);
    recorder->initialized = 0;
}
