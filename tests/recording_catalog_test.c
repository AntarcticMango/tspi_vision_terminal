#include "fmp4_muxer.h"
#include "recording_catalog.h"

#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int contains_name(const recording_catalog_entry_t *entries, int count,
                         const char *name)
{
    for (int i = 0; i < count; i++) {
        if (strcmp(entries[i].name, name) == 0) return 1;
    }
    return 0;
}

int main(void)
{
    char directory[] = "/tmp/recording_catalog_test_XXXXXX";
    char part_path[512];
    char legacy_path[512];
    char recovered_name[RECORDING_CATALOG_NAME_MAX];
    const char *part_name = "record_test.mp4.part";
    const char *legacy_name = "record_legacy.h264.part";
    const unsigned char extra[] = {
        0, 0, 0, 1, 0x67, 0x64, 0x00, 0x1f, 0xac, 0xd9, 0x40,
        0, 0, 0, 1, 0x68, 0xeb, 0xec, 0xb2, 0x2c,
    };
    const unsigned char idr[] = {
        0, 0, 0, 1, 0x65, 0x88, 0x84, 0x21,
    };
    const unsigned char incomplete[] = {0, 0, 0, 100, 'm', 'd', 'a', 't', 1};
    fmp4_parameter_sets_t sets = {0};
    fmp4_muxer_t muxer;
    recording_catalog_snapshot_t snapshot;
    struct stat st;
    off_t damaged_size;
    int fd;
    int contains_idr;

    assert(mkdtemp(directory) != NULL);
    snprintf(part_path, sizeof(part_path), "%s/%s", directory, part_name);
    snprintf(legacy_path, sizeof(legacy_path), "%s/%s", directory, legacy_name);
    assert(fmp4_parameter_sets_update(&sets, extra, sizeof(extra),
                                      &contains_idr) == 0);
    assert(fmp4_muxer_open(&muxer, part_path, 640, 360, 30, &sets) == 0);
    assert(fmp4_muxer_write_annexb_sample(&muxer, idr, sizeof(idr), 1) == 0);
    assert(fmp4_muxer_close(&muxer) == 0);

    fd = open(part_path, O_WRONLY | O_APPEND);
    assert(fd >= 0);
    assert(write(fd, incomplete, sizeof(incomplete)) == (ssize_t)sizeof(incomplete));
    assert(close(fd) == 0);
    assert(stat(part_path, &st) == 0);
    damaged_size = st.st_size;

    fd = open(legacy_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    assert(fd >= 0);
    assert(write(fd, "legacy", 6) == 6);
    assert(close(fd) == 0);

    assert(recording_catalog_list(directory, NULL, &snapshot) == 0);
    assert(snapshot.file_count == 0);
    assert(snapshot.abnormal_count == 2);
    assert(contains_name(snapshot.abnormal, snapshot.abnormal_count, part_name));
    assert(contains_name(snapshot.abnormal, snapshot.abnormal_count, legacy_name));

    /* 当前正在写入的 .part 不应被误报为异常录像。 */
    assert(recording_catalog_list(directory,
                                  "/tmp/record_test.mp4", &snapshot) == 0);
    assert(snapshot.abnormal_count == 1);
    assert(strcmp(snapshot.abnormal[0].name, legacy_name) == 0);

    assert(recording_catalog_recover(directory, part_name, recovered_name,
                                     sizeof(recovered_name)) == 0);
    assert(strcmp(recovered_name, "record_test.mp4") == 0);
    snprintf(part_path, sizeof(part_path), "%s/%s", directory, recovered_name);
    assert(stat(part_path, &st) == 0);
    assert(st.st_size < damaged_size);

    assert(recording_catalog_list(directory, NULL, &snapshot) == 0);
    assert(snapshot.file_count == 1);
    assert(snapshot.files[0].playable == 1);
    assert(snapshot.abnormal_count == 1);
    assert(snapshot.abnormal[0].recoverable == 0);

    assert(recording_catalog_open(directory, recovered_name, 0, &fd, NULL) == 0);
    assert(close(fd) == 0);
    assert(recording_catalog_open(directory, legacy_name, 0, &fd, NULL) < 0);
    assert(recording_catalog_open(directory, legacy_name, 1, &fd, NULL) == 0);
    assert(close(fd) == 0);
    assert(recording_catalog_delete_oldest(directory) == 1);
    assert(access(part_path, F_OK) < 0 && errno == ENOENT);
    assert(recording_catalog_delete_oldest(directory) == 0);
    assert(recording_catalog_delete(directory, legacy_name) == 0);
    assert(rmdir(directory) == 0);
    puts("recording_catalog_test: PASS");
    return 0;
}
