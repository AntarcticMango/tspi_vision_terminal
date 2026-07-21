#include "h264_recorder.h"

#include <assert.h>
#include <dirent.h>
#include <stdio.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static uint32_t read_u32(const unsigned char *data)
{
    return ((uint32_t)data[0] << 24) | ((uint32_t)data[1] << 16) |
           ((uint32_t)data[2] << 8) | data[3];
}

static void verify_fragmented_mp4(const char *path)
{
    unsigned char *data;
    struct stat st;
    FILE *file;
    size_t offset = 0;
    int saw_ftyp = 0;
    int saw_moov = 0;
    int saw_moof = 0;
    int saw_mdat = 0;

    assert(stat(path, &st) == 0);
    assert(st.st_size > 32);
    data = malloc((size_t)st.st_size);
    assert(data != NULL);
    file = fopen(path, "rb");
    assert(file != NULL);
    assert(fread(data, 1, (size_t)st.st_size, file) == (size_t)st.st_size);
    assert(fclose(file) == 0);

    while (offset + 8 <= (size_t)st.st_size) {
        uint32_t box_size = read_u32(data + offset);
        assert(box_size >= 8);
        assert(offset + box_size <= (size_t)st.st_size);
        if (memcmp(data + offset + 4, "ftyp", 4) == 0) saw_ftyp = 1;
        if (memcmp(data + offset + 4, "moov", 4) == 0) saw_moov = 1;
        if (memcmp(data + offset + 4, "moof", 4) == 0) saw_moof = 1;
        if (memcmp(data + offset + 4, "mdat", 4) == 0) saw_mdat = 1;
        offset += box_size;
    }
    assert(offset == (size_t)st.st_size);
    assert(saw_ftyp && saw_moov && saw_moof && saw_mdat);
    assert(memmem(data, (size_t)st.st_size, "soun", 4) != NULL);
    assert(memmem(data, (size_t)st.st_size, "mp4a", 4) != NULL);
    free(data);
}

static int collect_mp4_files(const char *directory,
                             char paths[][H264_RECORDER_PATH_MAX], int capacity)
{
    DIR *dir = opendir(directory);
    struct dirent *entry;
    int count = 0;
    assert(dir != NULL);
    while ((entry = readdir(dir)) != NULL) {
        size_t length = strlen(entry->d_name);
        assert(strstr(entry->d_name, ".part") == NULL);
        if (length < 4 || strcmp(entry->d_name + length - 4, ".mp4") != 0) {
            continue;
        }
        assert(count < capacity);
        snprintf(paths[count], H264_RECORDER_PATH_MAX, "%s/%s", directory,
                 entry->d_name);
        count++;
    }
    closedir(dir);
    return count;
}

static void remove_files(char paths[][H264_RECORDER_PATH_MAX], int count)
{
    for (int i = 0; i < count; i++) assert(unlink(paths[i]) == 0);
}

static int validate_test_storage(const char *directory, void *opaque)
{
    atomic_int *available = opaque;
    (void)directory;
    return atomic_load(available) ? 0 : H264_RECORDER_STORAGE_LOST;
}

static void wait_until_inactive(h264_recorder_t *recorder)
{
    for (int i = 0; i < 200 && h264_recorder_is_active(recorder); i++) {
        usleep(10000);
    }
    assert(!h264_recorder_is_active(recorder));
}

static void remove_directory_entries(const char *directory)
{
    DIR *dir = opendir(directory);
    struct dirent *entry;
    assert(dir != NULL);
    while ((entry = readdir(dir)) != NULL) {
        char path[H264_RECORDER_PATH_MAX + 256];
        int length;
        if (strcmp(entry->d_name, ".") == 0 ||
            strcmp(entry->d_name, "..") == 0) continue;
        length = snprintf(path, sizeof(path), "%s/%s", directory,
                          entry->d_name);
        assert(length >= 0 && (size_t)length < sizeof(path));
        assert(unlink(path) == 0);
    }
    assert(closedir(dir) == 0);
}

int main(void)
{
    char directory[] = "/tmp/h264_recorder_test_XXXXXX";
    char second_directory[H264_RECORDER_PATH_MAX];
    char unavailable_directory[H264_RECORDER_PATH_MAX];
    char paths[8][H264_RECORDER_PATH_MAX];
    h264_recorder_t recorder;
    h264_recorder_snapshot_t snapshot;
    const unsigned char extra[] = {
        0, 0, 0, 1, 0x67, 0x64, 0x00, 0x1f, 0xac, 0xd9, 0x40,
        0, 0, 0, 1, 0x68, 0xeb, 0xec, 0xb2, 0x2c,
    };
    const unsigned char idr[] = {
        0, 0, 0, 1, 0x67, 0x64, 0x00, 0x1f, 0xac, 0xd9, 0x40,
        0, 0, 0, 1, 0x68, 0xeb, 0xec, 0xb2, 0x2c,
        0, 0, 0, 1, 0x65, 0x88, 0x84, 0x21,
    };
    const unsigned char predicted[] = {0, 0, 0, 1, 0x41, 0x9a, 0x20};
    const unsigned char aac[] = {0x21, 0x10, 0x04, 0x60};
    h264_recorder_config_t config;
    int file_count;
    atomic_int storage_available = 1;

    assert(mkdtemp(directory) != NULL);
    snprintf(second_directory, sizeof(second_directory), "%s/second", directory);
    snprintf(unavailable_directory, sizeof(unavailable_directory),
             "%s/unavailable", directory);
    memset(&config, 0, sizeof(config));
    config.directory = directory;
    config.width = 640;
    config.height = 360;
    config.fps = 2;
    config.segment_duration_seconds = 2;
    config.codec_extra_data = extra;
    config.codec_extra_data_size = sizeof(extra);
    config.audio.enabled = 1;
    config.audio.sample_rate = 48000;
    config.audio.channels = 1;
    config.audio.bitrate = 64000;
    config.audio.frame_length = 1024;
    config.audio.decoder_config[0] = 0x11;
    config.audio.decoder_config[1] = 0x88;
    config.audio.decoder_config_size = 2;
    config.storage_validator = validate_test_storage;
    config.storage_validator_opaque = &storage_available;

    assert(h264_recorder_init(&recorder, &config) == 0);
    assert(h264_recorder_start(&recorder) == 0);
    h264_recorder_snapshot(&recorder, &snapshot);
    assert(snapshot.active == 1);
    assert(snapshot.waiting_for_idr == 1);
    assert(snapshot.segment_duration_seconds == 2);
    assert(h264_recorder_set_directory(&recorder, second_directory) ==
           H264_RECORDER_BUSY);

    /* IDR 前的预测帧不会创建一个不可独立解码的片段。 */
    assert(h264_recorder_push(&recorder, predicted, sizeof(predicted)) == 0);
    assert(h264_recorder_push(&recorder, idr, sizeof(idr)) == 0);
    assert(h264_recorder_push_audio(&recorder, aac, sizeof(aac),
                                    1000000, 1024) == 0);
    /* 某些编码器会把 SPS/PPS 作为独立 packet，不能把它当作写盘错误。 */
    assert(h264_recorder_push(&recorder, extra, sizeof(extra)) == 0);
    assert(h264_recorder_push(&recorder, predicted, sizeof(predicted)) == 0);
    assert(h264_recorder_push(&recorder, predicted, sizeof(predicted)) == 0);
    assert(h264_recorder_push(&recorder, predicted, sizeof(predicted)) == 0);
    /* 达到2秒后，下一个 IDR 成为新 MP4 片段的首帧。 */
    assert(h264_recorder_push(&recorder, idr, sizeof(idr)) == 0);
    assert(h264_recorder_stop(&recorder) == 0);
    assert(h264_recorder_take_idr_request(&recorder) == 0);

    h264_recorder_snapshot(&recorder, &snapshot);
    assert(snapshot.active == 0);
    assert(strcmp(snapshot.directory, directory) == 0);
    assert(snapshot.packets_written == 6);
    assert(snapshot.audio_packets_written == 1);
    assert(snapshot.files_completed == 2);
    assert(snapshot.write_errors == 0);
    assert(snapshot.bytes_written > sizeof(idr));
    file_count = collect_mp4_files(directory, paths, 8);
    assert(file_count == 2);
    for (int i = 0; i < file_count; i++) verify_fragmented_mp4(paths[i]);
    remove_files(paths, file_count);

    assert(h264_recorder_set_directory(&recorder, second_directory) == 0);
    assert(h264_recorder_start(&recorder) == 0);
    assert(h264_recorder_push(&recorder, idr, sizeof(idr)) == 0);
    assert(h264_recorder_stop(&recorder) == 0);
    file_count = collect_mp4_files(second_directory, paths, 8);
    assert(file_count == 1);
    verify_fragmented_mp4(paths[0]);
    remove_files(paths, file_count);

    /* 挂载校验失败发生在 mkdir 前，不能在失效挂载点下创建普通目录。 */
    atomic_store(&storage_available, 0);
    assert(h264_recorder_set_directory(&recorder, unavailable_directory) < 0);
    assert(access(unavailable_directory, F_OK) != 0);

    /* 录像过程中热拔卡：下一次周期校验停止写入并关闭当前 fd。 */
    atomic_store(&storage_available, 1);
    assert(h264_recorder_start(&recorder) == 0);
    assert(h264_recorder_push(&recorder, idr, sizeof(idr)) == 0);
    for (int i = 0; i < 200; i++) {
        h264_recorder_snapshot(&recorder, &snapshot);
        if (snapshot.packets_written >= 8) break;
        usleep(10000);
    }
    h264_recorder_snapshot(&recorder, &snapshot);
    assert(snapshot.packets_written >= 8);
    atomic_store(&storage_available, 0);
    sleep(1);
    assert(h264_recorder_push(&recorder, predicted, sizeof(predicted)) == 0);
    wait_until_inactive(&recorder);
    h264_recorder_snapshot(&recorder, &snapshot);
    assert(snapshot.write_errors == 1);
    assert(h264_recorder_stop(&recorder) < 0);
    remove_directory_entries(second_directory);

    h264_recorder_deinit(&recorder);
    assert(rmdir(second_directory) == 0);
    assert(rmdir(directory) == 0);
    puts("h264_recorder_test: PASS");
    return 0;
}
