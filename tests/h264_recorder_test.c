#include "h264_recorder.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

int main(void)
{
    char directory[] = "/tmp/h264_recorder_test_XXXXXX";
    h264_recorder_t recorder;
    h264_recorder_snapshot_t snapshot;
    const unsigned char packet[] = {0, 0, 0, 1, 0x65, 1, 2, 3};
    struct stat st;

    assert(mkdtemp(directory) != NULL);
    assert(h264_recorder_init(&recorder, directory) == 0);
    assert(h264_recorder_start(&recorder) == 0);
    assert(h264_recorder_push(&recorder, packet, sizeof(packet)) == 0);
    assert(h264_recorder_stop(&recorder) == 0);
    h264_recorder_snapshot(&recorder, &snapshot);
    assert(snapshot.active == 0);
    assert(snapshot.bytes_written == sizeof(packet));
    assert(snapshot.packets_written == 1);
    assert(snapshot.files_completed == 1);
    assert(stat(snapshot.current_path, &st) == 0);
    assert((size_t)st.st_size == sizeof(packet));
    h264_recorder_deinit(&recorder);
    assert(unlink(snapshot.current_path) == 0);
    assert(rmdir(directory) == 0);
    puts("h264_recorder_test: PASS");
    return 0;
}
