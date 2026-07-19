#include "recording_storage.h"

#include <stdio.h>
#include <string.h>
#include <unistd.h>

#define SDCARD_MOUNT_POINT "/media/sdcard0"
#define SDCARD_RECORD_DIRECTORY "/media/sdcard0/recordings"
#define USERDATA_MOUNT_POINT "/userdata"
#define USERDATA_RECORD_DIRECTORY "/userdata/recordings"
#define LOCAL_RECORD_DIRECTORY "./recordings"

static int path_has_prefix(const char *path, const char *prefix)
{
    size_t prefix_length = strlen(prefix);
    return strncmp(path, prefix, prefix_length) == 0 &&
           (path[prefix_length] == '\0' || path[prefix_length] == '/');
}

static int mount_option_present(const char *options, const char *wanted)
{
    size_t wanted_length = strlen(wanted);
    const char *option = options;

    while (option && *option) {
        const char *end = strchr(option, ',');
        size_t length = end ? (size_t)(end - option) : strlen(option);
        if (length == wanted_length &&
            strncmp(option, wanted, wanted_length) == 0) {
            return 1;
        }
        option = end ? end + 1 : NULL;
    }
    return 0;
}

static int is_mounted_at(const char *mount_point, int require_writable)
{
    FILE *file;
    char device[256];
    char target[RECORDING_STORAGE_PATH_MAX];
    char filesystem[64];
    char options[256];
    int dump;
    int pass;
    int mounted = 0;

    file = fopen("/proc/mounts", "r");
    if (!file) return 0;
    while (fscanf(file, "%255s %511s %63s %255s %d %d",
                  device, target, filesystem, options, &dump, &pass) == 6) {
        if (strcmp(target, mount_point) == 0) {
            mounted = !require_writable || mount_option_present(options, "rw");
            break;
        }
    }
    fclose(file);
    return mounted;
}

static int mounted_and_writable(const char *mount_point)
{
    return is_mounted_at(mount_point, 1) && access(mount_point, W_OK) == 0;
}

static int copy_directory(char *directory, size_t directory_size,
                          const char *value)
{
    int length;
    if (!directory || directory_size == 0) return -1;
    length = snprintf(directory, directory_size, "%s", value);
    return length >= 0 && (size_t)length < directory_size ? 0 : -1;
}

int recording_storage_resolve(const char *target_id,
                              char *directory, size_t directory_size)
{
    if (!target_id || !target_id[0]) return RECORDING_STORAGE_UNKNOWN;
    if (strcmp(target_id, "auto") == 0) {
        if (mounted_and_writable(SDCARD_MOUNT_POINT)) {
            return copy_directory(directory, directory_size,
                                  SDCARD_RECORD_DIRECTORY);
        }
        if (mounted_and_writable(USERDATA_MOUNT_POINT)) {
            return copy_directory(directory, directory_size,
                                  USERDATA_RECORD_DIRECTORY);
        }
        if (access(".", W_OK) == 0) {
            return copy_directory(directory, directory_size,
                                  LOCAL_RECORD_DIRECTORY);
        }
        return RECORDING_STORAGE_UNAVAILABLE;
    }
    if (strcmp(target_id, "sdcard") == 0) {
        if (!mounted_and_writable(SDCARD_MOUNT_POINT)) {
            return RECORDING_STORAGE_UNAVAILABLE;
        }
        return copy_directory(directory, directory_size,
                              SDCARD_RECORD_DIRECTORY);
    }
    if (strcmp(target_id, "userdata") == 0) {
        if (!mounted_and_writable(USERDATA_MOUNT_POINT)) {
            return RECORDING_STORAGE_UNAVAILABLE;
        }
        return copy_directory(directory, directory_size,
                              USERDATA_RECORD_DIRECTORY);
    }
    if (strcmp(target_id, "local") == 0) {
        if (access(".", W_OK) != 0) return RECORDING_STORAGE_UNAVAILABLE;
        return copy_directory(directory, directory_size, LOCAL_RECORD_DIRECTORY);
    }
    return RECORDING_STORAGE_UNKNOWN;
}

int recording_storage_validate_directory(const char *directory)
{
    if (!directory || !directory[0]) return RECORDING_STORAGE_UNAVAILABLE;
    if (path_has_prefix(directory, SDCARD_MOUNT_POINT)) {
        return mounted_and_writable(SDCARD_MOUNT_POINT)
                   ? 0
                   : RECORDING_STORAGE_UNAVAILABLE;
    }
    if (path_has_prefix(directory, USERDATA_MOUNT_POINT)) {
        return mounted_and_writable(USERDATA_MOUNT_POINT)
                   ? 0
                   : RECORDING_STORAGE_UNAVAILABLE;
    }
    return 0;
}
