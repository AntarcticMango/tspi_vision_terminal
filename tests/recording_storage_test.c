#include "recording_storage.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

int main(void)
{
    char directory[RECORDING_STORAGE_PATH_MAX];
    int result;

    assert(recording_storage_resolve("local", directory, sizeof(directory)) == 0);
    assert(strcmp(directory, "./recordings") == 0);
    assert(recording_storage_validate_directory(directory) == 0);

    assert(recording_storage_resolve("auto", directory, sizeof(directory)) == 0);
    assert(directory[0] != '\0');
    assert(recording_storage_validate_directory(directory) == 0);

    assert(recording_storage_resolve("unknown", directory, sizeof(directory)) ==
           RECORDING_STORAGE_UNKNOWN);
    result = recording_storage_resolve("sdcard", directory, sizeof(directory));
    assert(result == 0 || result == RECORDING_STORAGE_UNAVAILABLE);
    if (result == 0) {
        assert(strcmp(directory, "/media/sdcard0/recordings") == 0);
        assert(recording_storage_validate_directory(directory) == 0);
    } else {
        assert(recording_storage_validate_directory(
                   "/media/sdcard0/recordings") ==
               RECORDING_STORAGE_UNAVAILABLE);
    }
    result = recording_storage_resolve("userdata", directory,
                                       sizeof(directory));
    assert(result == 0 || result == RECORDING_STORAGE_UNAVAILABLE);
    if (result == 0) {
        assert(strcmp(directory, "/userdata/recordings") == 0);
        assert(recording_storage_validate_directory(directory) == 0);
    }
    puts("recording_storage_test: PASS");
    return 0;
}
