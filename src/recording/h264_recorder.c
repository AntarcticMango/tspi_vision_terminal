#include "recording/h264_recorder.h"

#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <time.h>
#include <unistd.h>

#include "common/logger.h"
#include "recording/recording_catalog.h"

static int validate_storage_target(h264_recorder_t *recorder,
                                   const char *directory)
{
    if (!recorder->storage_validator) return 0;
    if (recorder->storage_validator(directory,
                                    recorder->storage_validator_opaque) < 0) {
        LOG_ERROR("h264_recorder: storage validation failed; stopping before "
                  "write: %s\n", directory);
        return H264_RECORDER_STORAGE_LOST;
    }
    return 0;
}

static int check_storage_space(h264_recorder_t *recorder)
{
    struct statvfs fs;
    char directory[H264_RECORDER_PATH_MAX];
    uint64_t minimum;
    uint64_t available;
    int policy;
    time_t now = time(NULL);

    pthread_mutex_lock(&recorder->mutex);
    if (recorder->stopped_by_space) {
        pthread_mutex_unlock(&recorder->mutex);
        return H264_RECORDER_SPACE_STOPPED;
    }
    if (now == recorder->last_space_check) {
        pthread_mutex_unlock(&recorder->mutex);
        return 0;
    }
    recorder->last_space_check = now;
    snprintf(directory, sizeof(directory), "%s", recorder->directory);
    minimum = recorder->minimum_free_bytes;
    policy = recorder->full_policy;
    pthread_mutex_unlock(&recorder->mutex);

    if (validate_storage_target(recorder, directory) < 0) {
        return H264_RECORDER_STORAGE_LOST;
    }
    if (statvfs(directory, &fs) < 0) return -1;
    available = (uint64_t)fs.f_bavail * (uint64_t)fs.f_frsize;
    if (available > minimum) return 0;
    if (policy == H264_RECORDER_FULL_STOP) {
        LOG_WARN("h264_recorder: available space reached limit; stopping recording\n");
        return H264_RECORDER_SPACE_STOPPED;
    }
    for (int deleted = 0; deleted < 16 && available <= minimum; deleted++) {
        int result = recording_catalog_delete_oldest(directory);
        if (result <= 0) return H264_RECORDER_SPACE_STOPPED;
        if (statvfs(directory, &fs) < 0) return -1;
        available = (uint64_t)fs.f_bavail * (uint64_t)fs.f_frsize;
    }
    return available > minimum ? 0 : H264_RECORDER_SPACE_STOPPED;
}

static void free_packet(h264_record_packet_t *packet)
{
    free(packet->data);
    memset(packet, 0, sizeof(*packet));
}

static int ensure_directory(const char *directory)
{
    struct stat st;
    if (mkdir(directory, 0755) == 0) return 0;
    if (errno != EEXIST || stat(directory, &st) < 0 || !S_ISDIR(st.st_mode)) {
        return -1;
    }
    return 0;
}

/* 文件创建或重命名后同步目录项；部分文件系统不支持目录 fsync，EINVAL 可忽略。 */
static void sync_directory_best_effort(const char *directory)
{
    int fd = open(directory, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) return;
    if (fsync(fd) < 0 && errno != EINVAL) {
        LOG_WARN("h264_recorder: warning: cannot sync directory %s: %s\n",
                 directory, strerror(errno));
    }
    close(fd);
}

static int open_segment(h264_recorder_t *recorder, int64_t origin_pts_us)
{
    struct timespec ts;
    struct tm tm_value;
    char timestamp[32];
    char directory[H264_RECORDER_PATH_MAX];
    char current_path[H264_RECORDER_PATH_MAX];
    char temporary_path[H264_RECORDER_PATH_MAX];
    unsigned long sequence;
    uint64_t header_bytes;
    fmp4_muxer_config_t muxer_config;

    pthread_mutex_lock(&recorder->mutex);
    snprintf(directory, sizeof(directory), "%s", recorder->directory);
    pthread_mutex_unlock(&recorder->mutex);

    if (validate_storage_target(recorder, directory) < 0) return -1;

    clock_gettime(CLOCK_REALTIME, &ts);
    localtime_r(&ts.tv_sec, &tm_value);
    strftime(timestamp, sizeof(timestamp), "%Y%m%d_%H%M%S", &tm_value);
    for (int attempt = 0; attempt < 1000; attempt++) {
        pthread_mutex_lock(&recorder->mutex);
        sequence = ++recorder->segment_sequence;
        pthread_mutex_unlock(&recorder->mutex);
        snprintf(current_path, sizeof(current_path),
                 "%.390s/record_%.20s_%03u_%06lu.mp4", directory, timestamp,
                 (unsigned int)(ts.tv_nsec / 1000000L), sequence);
        snprintf(temporary_path, sizeof(temporary_path), "%.500s.part",
                 current_path);
        if (access(current_path, F_OK) != 0 && errno == ENOENT &&
            access(temporary_path, F_OK) != 0 && errno == ENOENT) {
            break;
        }
        current_path[0] = '\0';
    }
    if (!current_path[0]) return -1;

    memset(&muxer_config, 0, sizeof(muxer_config));
    muxer_config.width = recorder->width;
    muxer_config.height = recorder->height;
    muxer_config.fps = recorder->fps;
    muxer_config.timeline_origin_us = origin_pts_us;
    muxer_config.parameter_sets = &recorder->parameter_sets;
    muxer_config.audio = recorder->audio.enabled ? &recorder->audio : NULL;
    if (fmp4_muxer_open_av(&recorder->muxer, temporary_path,
                           &muxer_config) < 0) {
        return -1;
    }
    sync_directory_best_effort(directory);
    header_bytes = recorder->muxer.bytes_written;
    pthread_mutex_lock(&recorder->mutex);
    snprintf(recorder->current_path, sizeof(recorder->current_path), "%s",
             current_path);
    snprintf(recorder->temporary_path, sizeof(recorder->temporary_path), "%s",
             temporary_path);
    recorder->bytes_written += (unsigned long)header_bytes;
    recorder->segment_frames = 0;
    recorder->segment_start_pts_us = origin_pts_us;
    recorder->waiting_for_idr = 0;
    pthread_mutex_unlock(&recorder->mutex);
    LOG_INFO("h264_recorder: MP4 segment started %s\n", current_path);
    return 0;
}

static int complete_segment(h264_recorder_t *recorder)
{
    char current_path[H264_RECORDER_PATH_MAX];
    char temporary_path[H264_RECORDER_PATH_MAX];
    char directory[H264_RECORDER_PATH_MAX];
    int result;

    if (!recorder->muxer.file) return 0;
    pthread_mutex_lock(&recorder->mutex);
    snprintf(current_path, sizeof(current_path), "%s", recorder->current_path);
    snprintf(temporary_path, sizeof(temporary_path), "%s",
             recorder->temporary_path);
    snprintf(directory, sizeof(directory), "%s", recorder->directory);
    pthread_mutex_unlock(&recorder->mutex);

    result = fmp4_muxer_close(&recorder->muxer);
    if (result == 0 && rename(temporary_path, current_path) < 0) {
        result = -1;
    } else if (result == 0) {
        sync_directory_best_effort(directory);
    }
    pthread_mutex_lock(&recorder->mutex);
    if (result == 0) {
        recorder->files_completed++;
        recorder->temporary_path[0] = '\0';
    }
    pthread_mutex_unlock(&recorder->mutex);
    LOG_INFO("h264_recorder: MP4 segment %s %s\n", current_path,
             result == 0 ? "completed" : "left as .part after error");
    return result;
}

static int write_packet(h264_recorder_t *recorder,
                        const h264_record_packet_t *packet)
{
    int contains_idr = 0;
    uint64_t before;
    uint64_t after;
    uint64_t limit_frames;
    int write_result;

    write_result = check_storage_space(recorder);
    if (write_result < 0) return write_result;
    if (packet->media_type == H264_RECORD_MEDIA_AUDIO) {
        if (!recorder->audio.enabled || !recorder->muxer.file) return 0;
        before = recorder->muxer.bytes_written;
        write_result = fmp4_muxer_write_aac_sample(
            &recorder->muxer, packet->data, packet->size, packet->pts_us,
            packet->duration_samples);
        if (write_result < 0) return -1;
        if (write_result > 0) return 0;
        after = recorder->muxer.bytes_written;
        pthread_mutex_lock(&recorder->mutex);
        recorder->bytes_written += (unsigned long)(after - before);
        recorder->packets_written++;
        recorder->audio_packets_written++;
        pthread_mutex_unlock(&recorder->mutex);
        return 0;
    }
    if (packet->media_type != H264_RECORD_MEDIA_VIDEO) return -1;
    if (fmp4_parameter_sets_update(&recorder->parameter_sets,
                                   packet->data, packet->size,
                                   &contains_idr) < 0) {
        return -1;
    }
    if (recorder->write_failed) return -1;

    if (recorder->muxer.file && recorder->rotate_pending && contains_idr) {
        if (complete_segment(recorder) < 0 ||
            open_segment(recorder, packet->pts_us) < 0) {
            return -1;
        }
        pthread_mutex_lock(&recorder->mutex);
        recorder->rotate_pending = 0;
        pthread_mutex_unlock(&recorder->mutex);
    } else if (!recorder->muxer.file) {
        if (!contains_idr) return 0;
        if (!fmp4_parameter_sets_ready(&recorder->parameter_sets) ||
            open_segment(recorder, packet->pts_us) < 0) {
            return -1;
        }
    }

    before = recorder->muxer.bytes_written;
    write_result = fmp4_muxer_write_annexb_sample_timed(
        &recorder->muxer, packet->data, packet->size, contains_idr,
        packet->pts_us);
    if (write_result < 0) return -1;
    if (write_result > 0) return 0;
    if (contains_idr && fmp4_muxer_flush(&recorder->muxer) < 0) return -1;
    after = recorder->muxer.bytes_written;

    pthread_mutex_lock(&recorder->mutex);
    recorder->bytes_written += (unsigned long)(after - before);
    recorder->packets_written++;
    recorder->segment_frames++;
    limit_frames = (uint64_t)recorder->segment_duration_seconds *
                   (uint64_t)recorder->fps;
    if (!recorder->rotate_pending &&
        ((packet->pts_us >= 0 && recorder->segment_start_pts_us >= 0 &&
          packet->pts_us - recorder->segment_start_pts_us >=
              (int64_t)recorder->segment_duration_seconds * 1000000LL) ||
         ((packet->pts_us < 0 || recorder->segment_start_pts_us < 0) &&
          recorder->segment_frames >= limit_frames))) {
        recorder->rotate_pending = 1;
        recorder->idr_request_pending = 1;
    }
    pthread_mutex_unlock(&recorder->mutex);
    return 0;
}

static void *recorder_thread(void *opaque)
{
    h264_recorder_t *recorder = opaque;

    for (;;) {
        h264_record_packet_t packet;
        int result;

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
        pthread_mutex_unlock(&recorder->mutex);

        result = write_packet(recorder, &packet);
        free_packet(&packet);
        if (result < 0 && recorder->muxer.file) {
            if (result == H264_RECORDER_SPACE_STOPPED) {
                /* 预留阈值通常仍有空间，尽量正常收尾当前分段。 */
                (void)complete_segment(recorder);
            } else {
                /* 写盘失败时保留 .part 供目录恢复。 */
                (void)fmp4_muxer_close(&recorder->muxer);
            }
        }

        pthread_mutex_lock(&recorder->mutex);
        if (result < 0) {
            recorder->packets_dropped++;
            if (result == H264_RECORDER_SPACE_STOPPED) {
                recorder->stopped_by_space = 1;
            } else {
                if (!recorder->write_failed) recorder->write_errors++;
                recorder->write_failed = 1;
            }
            recorder->active = 0;
            recorder->waiting_for_idr = 0;
        }
        recorder->writer_busy = 0;
        if (recorder->count == 0) pthread_cond_broadcast(&recorder->drained);
        pthread_mutex_unlock(&recorder->mutex);
    }
    return NULL;
}

int h264_recorder_init(h264_recorder_t *recorder,
                       const h264_recorder_config_t *config)
{
    int contains_idr;
    struct statvfs fs;
    if (!recorder || !config || !config->directory ||
        !config->directory[0] || strlen(config->directory) > 390 ||
        config->width <= 0 || config->height <= 0 || config->fps <= 0) {
        return -1;
    }
    memset(recorder, 0, sizeof(*recorder));
    snprintf(recorder->directory, sizeof(recorder->directory), "%s",
             config->directory);
    recorder->width = config->width;
    recorder->height = config->height;
    recorder->fps = config->fps;
    recorder->segment_duration_seconds = config->segment_duration_seconds > 0
        ? config->segment_duration_seconds
        : H264_RECORDER_DEFAULT_SEGMENT_SECONDS;
    recorder->full_policy = H264_RECORDER_FULL_STOP;
    recorder->storage_validator = config->storage_validator;
    recorder->storage_validator_opaque = config->storage_validator_opaque;
    recorder->audio = config->audio;
    if (recorder->audio.enabled &&
        (recorder->audio.sample_rate <= 0 || recorder->audio.channels <= 0 ||
         recorder->audio.bitrate <= 0 || recorder->audio.frame_length == 0 ||
         recorder->audio.decoder_config_size == 0 ||
         recorder->audio.decoder_config_size >
             sizeof(recorder->audio.decoder_config))) {
        return -1;
    }
    if (statvfs(config->directory, &fs) == 0) {
        recorder->minimum_free_bytes =
            ((uint64_t)fs.f_blocks * (uint64_t)fs.f_frsize) / 10U;
    }
    if (config->codec_extra_data && config->codec_extra_data_size > 0 &&
        fmp4_parameter_sets_update(&recorder->parameter_sets,
                                   config->codec_extra_data,
                                   config->codec_extra_data_size,
                                   &contains_idr) < 0) {
        return -1;
    }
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
    struct statvfs fs;
    if (!recorder || !recorder->initialized) return -1;
    pthread_mutex_lock(&recorder->mutex);
    if (recorder->active) {
        pthread_mutex_unlock(&recorder->mutex);
        return 0;
    }
    if (recorder->writer_busy || recorder->count > 0 || recorder->muxer.file) {
        pthread_mutex_unlock(&recorder->mutex);
        return H264_RECORDER_BUSY;
    }
    if (validate_storage_target(recorder, recorder->directory) < 0 ||
        ensure_directory(recorder->directory) < 0 ||
        access(recorder->directory, W_OK) != 0) {
        pthread_mutex_unlock(&recorder->mutex);
        return -1;
    }
    if (!recorder->storage_policy_configured &&
        statvfs(recorder->directory, &fs) == 0) {
        /* 默认最多使用文件系统的 90%，给系统和文件收尾预留 10%。 */
        recorder->minimum_free_bytes =
            ((uint64_t)fs.f_blocks * (uint64_t)fs.f_frsize) / 10U;
    }
    recorder->active = 1;
    recorder->waiting_for_idr = 1;
    recorder->rotate_pending = 0;
    recorder->idr_request_pending = 0;
    recorder->write_failed = 0;
    recorder->stopped_by_space = 0;
    recorder->last_space_check = 0;
    recorder->segment_frames = 0;
    recorder->segment_start_pts_us = -1;
    recorder->current_path[0] = '\0';
    recorder->temporary_path[0] = '\0';
    pthread_mutex_unlock(&recorder->mutex);
    LOG_INFO("h264_recorder: waiting for IDR to start fragmented MP4\n");
    return 0;
}

int h264_recorder_stop(h264_recorder_t *recorder)
{
    int result = 0;
    if (!recorder || !recorder->initialized) return -1;
    pthread_mutex_lock(&recorder->mutex);
    recorder->active = 0;
    while (recorder->count > 0 || recorder->writer_busy) {
        pthread_cond_wait(&recorder->drained, &recorder->mutex);
    }
    recorder->writer_busy = 1;
    pthread_mutex_unlock(&recorder->mutex);

    if (recorder->muxer.file) result = complete_segment(recorder);

    pthread_mutex_lock(&recorder->mutex);
    if (result < 0 && !recorder->write_failed) recorder->write_errors++;
    recorder->writer_busy = 0;
    recorder->waiting_for_idr = 0;
    recorder->rotate_pending = 0;
    recorder->idr_request_pending = 0;
    if (recorder->write_failed) result = -1;
    pthread_cond_broadcast(&recorder->drained);
    pthread_mutex_unlock(&recorder->mutex);
    return result;
}

int h264_recorder_set_directory(h264_recorder_t *recorder,
                                const char *directory)
{
    int result = 0;
    if (!recorder || !recorder->initialized || !directory || !directory[0] ||
        strlen(directory) > 390) {
        return -1;
    }
    pthread_mutex_lock(&recorder->mutex);
    if (recorder->active || recorder->writer_busy || recorder->count > 0 ||
        recorder->muxer.file) {
        pthread_mutex_unlock(&recorder->mutex);
        return H264_RECORDER_BUSY;
    }
    if (validate_storage_target(recorder, directory) < 0 ||
        ensure_directory(directory) < 0 || access(directory, W_OK) != 0) {
        result = -1;
    } else {
        struct statvfs fs;
        snprintf(recorder->directory, sizeof(recorder->directory), "%s",
                 directory);
        if (!recorder->storage_policy_configured && statvfs(directory, &fs) == 0) {
            recorder->minimum_free_bytes =
                ((uint64_t)fs.f_blocks * (uint64_t)fs.f_frsize) / 10U;
        }
        recorder->current_path[0] = '\0';
        recorder->temporary_path[0] = '\0';
    }
    pthread_mutex_unlock(&recorder->mutex);
    if (result == 0) {
        LOG_INFO("h264_recorder: directory changed to %s\n", directory);
    }
    return result;
}

int h264_recorder_set_storage_policy(h264_recorder_t *recorder,
                                     int full_policy,
                                     uint64_t minimum_free_bytes)
{
    if (!recorder || !recorder->initialized ||
        (full_policy != H264_RECORDER_FULL_STOP &&
         full_policy != H264_RECORDER_FULL_DELETE_OLDEST)) return -1;
    pthread_mutex_lock(&recorder->mutex);
    recorder->full_policy = full_policy;
    recorder->minimum_free_bytes = minimum_free_bytes;
    recorder->storage_policy_configured = 1;
    recorder->last_space_check = 0;
    pthread_mutex_unlock(&recorder->mutex);
    return 0;
}

static int h264_recorder_push_packet(h264_recorder_t *recorder,
                                     h264_record_media_type_t media_type,
                                     const void *data, size_t size,
                                     int64_t pts_us,
                                     uint32_t duration_samples)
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
    recorder->queue[recorder->tail].media_type = media_type;
    recorder->queue[recorder->tail].pts_us = pts_us;
    recorder->queue[recorder->tail].duration_samples = duration_samples;
    recorder->tail = (recorder->tail + 1) % H264_RECORDER_QUEUE_CAPACITY;
    recorder->count++;
    pthread_cond_signal(&recorder->not_empty);
    pthread_mutex_unlock(&recorder->mutex);
    return 0;
}

int h264_recorder_push(h264_recorder_t *recorder, const void *data, size_t size)
{
    return h264_recorder_push_video_timed(recorder, data, size, -1);
}

int h264_recorder_push_video_timed(h264_recorder_t *recorder,
                                   const void *data, size_t size,
                                   int64_t pts_us)
{
    return h264_recorder_push_packet(recorder, H264_RECORD_MEDIA_VIDEO,
                                     data, size, pts_us, 0);
}

int h264_recorder_push_audio(h264_recorder_t *recorder,
                             const void *data, size_t size,
                             int64_t pts_us, uint32_t duration_samples)
{
    if (!recorder || !recorder->audio.enabled || pts_us < 0 ||
        duration_samples == 0) return -1;
    return h264_recorder_push_packet(recorder, H264_RECORD_MEDIA_AUDIO,
                                     data, size, pts_us,
                                     duration_samples);
}

int h264_recorder_take_idr_request(h264_recorder_t *recorder)
{
    int pending;
    if (!recorder || !recorder->initialized) return 0;
    pthread_mutex_lock(&recorder->mutex);
    pending = recorder->idr_request_pending;
    recorder->idr_request_pending = 0;
    pthread_mutex_unlock(&recorder->mutex);
    return pending;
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
    snapshot->audio_packets_written = recorder->audio_packets_written;
    snapshot->files_completed = recorder->files_completed;
    snapshot->write_errors = recorder->write_errors;
    snapshot->waiting_for_idr = recorder->waiting_for_idr;
    snapshot->segment_duration_seconds = recorder->segment_duration_seconds;
    snapshot->full_policy = recorder->full_policy;
    snapshot->minimum_free_bytes = recorder->minimum_free_bytes;
    snapshot->stopped_by_space = recorder->stopped_by_space;
    snprintf(snapshot->directory, sizeof(snapshot->directory), "%s",
             recorder->directory);
    snprintf(snapshot->current_path, sizeof(snapshot->current_path), "%s",
             recorder->current_path);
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
