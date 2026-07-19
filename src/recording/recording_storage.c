#include "recording/recording_storage.h"

#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/statvfs.h>
#include <unistd.h>

#define PROC_MOUNTINFO_PATH "/proc/self/mountinfo"
#define SYS_CLASS_BLOCK_PATH "/sys/class/block"
#define USERDATA_MOUNT_POINT "/userdata"
#define USERDATA_RECORD_DIRECTORY "/userdata/recordings"
#define LOCAL_RECORD_DIRECTORY "./recordings"
#define MOUNT_MAX 128

typedef struct storage_mount {
    char source[256];
    char target[RECORDING_STORAGE_PATH_MAX];
    int writable;
} storage_mount_t;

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
            strncmp(option, wanted, wanted_length) == 0) return 1;
        option = end ? end + 1 : NULL;
    }
    return 0;
}

/* mountinfo uses octal escapes for spaces, tabs, newlines and backslashes. */
static void mountinfo_unescape(char *value)
{
    char *read = value;
    char *write = value;
    while (*read) {
        if (read[0] == '\\' && read[1] >= '0' && read[1] <= '7' &&
            read[2] >= '0' && read[2] <= '7' &&
            read[3] >= '0' && read[3] <= '7') {
            *write++ = (char)((read[1] - '0') * 64 +
                              (read[2] - '0') * 8 + read[3] - '0');
            read += 4;
        } else {
            *write++ = *read++;
        }
    }
    *write = '\0';
}

static size_t read_mounts(const char *mountinfo_path,
                          storage_mount_t *mounts, size_t capacity)
{
    FILE *file = fopen(mountinfo_path, "r");
    char line[2048];
    size_t count = 0;

    if (!file) return 0;
    while (count < capacity && fgets(line, sizeof(line), file)) {
        char *separator = strstr(line, " - ");
        char *fields[8];
        char *token;
        char *save = NULL;
        size_t field_count = 0;
        char source[256];

        if (!separator) continue;
        *separator = '\0';
        token = strtok_r(line, " ", &save);
        while (token && field_count < sizeof(fields) / sizeof(fields[0])) {
            fields[field_count++] = token;
            token = strtok_r(NULL, " ", &save);
        }
        /* id parent major:minor root mount-point mount-options ... */
        if (field_count < 6) continue;
        if (sscanf(separator + 3, "%*63s %255s", source) != 1) continue;

        snprintf(mounts[count].source, sizeof(mounts[count].source), "%s",
                 source);
        snprintf(mounts[count].target, sizeof(mounts[count].target), "%s",
                 fields[4]);
        mountinfo_unescape(mounts[count].source);
        mountinfo_unescape(mounts[count].target);
        mounts[count].writable = mount_option_present(fields[5], "rw");
        count++;
    }
    fclose(file);
    return count;
}

static int mmc_parent_name(const char *source, char *parent,
                           size_t parent_size)
{
    const char *name = strrchr(source, '/');
    const char *number;
    const char *cursor;
    const char *partition;
    size_t length;

    name = name ? name + 1 : source;
    if (strncmp(name, "mmcblk", 6) != 0) return 0;
    number = name + 6;
    if (!isdigit((unsigned char)*number)) return 0;
    cursor = number;
    while (isdigit((unsigned char)*cursor)) cursor++;
    if (*cursor != '\0') {
        if (*cursor++ != 'p' || !isdigit((unsigned char)*cursor)) return 0;
        while (isdigit((unsigned char)*cursor)) cursor++;
        if (*cursor != '\0') return 0;
    }
    partition = strchr(number, 'p');
    length = partition ? (size_t)(partition - name) : strlen(name);
    if (length + 1 > parent_size) return 0;
    memcpy(parent, name, length);
    parent[length] = '\0';
    return 1;
}

static int mmc_is_removable(const char *sys_class_block_path,
                            const char *parent)
{
    char path[RECORDING_STORAGE_PATH_MAX];
    char value[16];
    FILE *file;

    if (snprintf(path, sizeof(path), "%s/%s/removable",
                 sys_class_block_path, parent) >= (int)sizeof(path)) return 0;
    file = fopen(path, "r");
    if (!file) return 0;
    if (!fgets(value, sizeof(value), file)) value[0] = '\0';
    fclose(file);
    return strtol(value, NULL, 10) == 1;
}

/*
 * Some RK356X kernels report a removable SD slot as removable=0.  Accept the
 * conventional sdcard/sdcardN mount name as a narrow compatibility fallback;
 * the caller still requires a writable mmcblk mount and excludes /userdata.
 */
static int mount_name_is_sdcard(const char *mount_point)
{
    const char *name = strrchr(mount_point, '/');
    const char *cursor;

    name = name ? name + 1 : mount_point;
    if (strncmp(name, "sdcard", 6) != 0) return 0;
    cursor = name + 6;
    if (*cursor == '\0') return 1;
    while (isdigit((unsigned char)*cursor)) cursor++;
    return *cursor == '\0';
}

static int copy_record_directory(char *directory, size_t directory_size,
                                 const char *mount_point)
{
    int length;
    if (!directory || directory_size == 0) return -1;
    length = snprintf(directory, directory_size, "%s/recordings", mount_point);
    return length >= 0 && (size_t)length < directory_size ? 0 : -1;
}

static int copy_directory(char *directory, size_t directory_size,
                          const char *value)
{
    int length;
    if (!directory || directory_size == 0) return -1;
    length = snprintf(directory, directory_size, "%s", value);
    return length >= 0 && (size_t)length < directory_size ? 0 : -1;
}

static int mount_is_usable(const storage_mount_t *mount)
{
    return mount->writable && access(mount->target, W_OK) == 0;
}

static const storage_mount_t *find_external_sd(storage_mount_t *mounts,
                                                size_t count,
                                                const char *sys_path)
{
    size_t i;
    for (i = 0; i < count; i++) {
        char parent[64];
        if (strcmp(mounts[i].target, "/") == 0 ||
            strcmp(mounts[i].target, USERDATA_MOUNT_POINT) == 0 ||
            !mount_is_usable(&mounts[i])) continue;
        if (mmc_parent_name(mounts[i].source, parent, sizeof(parent)) &&
            (mmc_is_removable(sys_path, parent) ||
             mount_name_is_sdcard(mounts[i].target))) return &mounts[i];
    }
    return NULL;
}

static const storage_mount_t *find_mount_at(storage_mount_t *mounts,
                                             size_t count,
                                             const char *target)
{
    size_t i;
    for (i = 0; i < count; i++) {
        if (strcmp(mounts[i].target, target) == 0) return &mounts[i];
    }
    return NULL;
}

int recording_storage_resolve_with_paths(const char *target_id,
                                         const char *mountinfo_path,
                                         const char *sys_class_block_path,
                                         char *directory,
                                         size_t directory_size)
{
    storage_mount_t mounts[MOUNT_MAX];
    size_t count;
    const storage_mount_t *sd;
    const storage_mount_t *userdata;

    if (!target_id || !target_id[0]) return RECORDING_STORAGE_UNKNOWN;
    if (strcmp(target_id, "local") == 0) {
        return access(".", W_OK) == 0
                   ? copy_directory(directory, directory_size,
                                    LOCAL_RECORD_DIRECTORY)
                   : RECORDING_STORAGE_UNAVAILABLE;
    }

    count = read_mounts(mountinfo_path, mounts, MOUNT_MAX);
    sd = find_external_sd(mounts, count, sys_class_block_path);
    userdata = find_mount_at(mounts, count, USERDATA_MOUNT_POINT);

    if (strcmp(target_id, "sdcard") == 0) {
        return sd ? copy_record_directory(directory, directory_size, sd->target)
                  : RECORDING_STORAGE_UNAVAILABLE;
    }
    if (strcmp(target_id, "userdata") == 0) {
        return userdata && mount_is_usable(userdata)
                   ? copy_directory(directory, directory_size,
                                    USERDATA_RECORD_DIRECTORY)
                   : RECORDING_STORAGE_UNAVAILABLE;
    }
    if (strcmp(target_id, "auto") == 0) {
        if (sd) return copy_record_directory(directory, directory_size,
                                             sd->target);
        if (userdata && mount_is_usable(userdata)) {
            return copy_directory(directory, directory_size,
                                  USERDATA_RECORD_DIRECTORY);
        }
        return access(".", W_OK) == 0
                   ? copy_directory(directory, directory_size,
                                    LOCAL_RECORD_DIRECTORY)
                   : RECORDING_STORAGE_UNAVAILABLE;
    }
    return RECORDING_STORAGE_UNKNOWN;
}

int recording_storage_resolve(const char *target_id,
                              char *directory, size_t directory_size)
{
    return recording_storage_resolve_with_paths(target_id,
                                                PROC_MOUNTINFO_PATH,
                                                SYS_CLASS_BLOCK_PATH,
                                                directory, directory_size);
}

int recording_storage_validate_directory(const char *directory)
{
    storage_mount_t mounts[MOUNT_MAX];
    size_t count;
    size_t i;

    if (!directory || !directory[0]) return RECORDING_STORAGE_UNAVAILABLE;
    if (directory[0] != '/') return 0;
    count = read_mounts(PROC_MOUNTINFO_PATH, mounts, MOUNT_MAX);
    for (i = 0; i < count; i++) {
        if (path_has_prefix(directory, mounts[i].target) &&
            strcmp(mounts[i].target, "/") != 0) {
            return mount_is_usable(&mounts[i])
                       ? 0 : RECORDING_STORAGE_UNAVAILABLE;
        }
    }
    /* Absolute custom paths on the root filesystem remain supported. */
    return 0;
}

int recording_storage_sdcard_status(char *mount_point,
                                    size_t mount_point_size)
{
    storage_mount_t mounts[MOUNT_MAX];
    const storage_mount_t *sd;
    size_t count = read_mounts(PROC_MOUNTINFO_PATH, mounts, MOUNT_MAX);

    sd = find_external_sd(mounts, count, SYS_CLASS_BLOCK_PATH);
    if (!sd) {
        if (mount_point && mount_point_size) mount_point[0] = '\0';
        return 0;
    }
    return copy_directory(mount_point, mount_point_size, sd->target) == 0
               ? 1 : -1;
}

int recording_storage_sdcard_snapshot(recording_storage_status_t *snapshot)
{
    struct statvfs fs;
    int status;

    if (!snapshot) return -1;
    memset(snapshot, 0, sizeof(*snapshot));
    status = recording_storage_sdcard_status(snapshot->mount_point,
                                             sizeof(snapshot->mount_point));
    if (status <= 0) return status;
    if (statvfs(snapshot->mount_point, &fs) < 0) return -1;
    snapshot->mounted = 1;
    snapshot->total_bytes = (uint64_t)fs.f_blocks * (uint64_t)fs.f_frsize;
    snapshot->available_bytes = (uint64_t)fs.f_bavail * (uint64_t)fs.f_frsize;
    return 1;
}

int recording_storage_path_snapshot(const char *path,
                                    recording_storage_status_t *snapshot)
{
    struct statvfs fs;
    char existing[RECORDING_STORAGE_PATH_MAX];
    if (!path || !path[0] || !snapshot) return -1;
    memset(snapshot, 0, sizeof(*snapshot));
    if (snprintf(existing, sizeof(existing), "%s", path) >=
        (int)sizeof(existing)) return -1;
    while (statvfs(existing, &fs) < 0) {
        char *slash;
        if (errno != ENOENT) return -1;
        slash = strrchr(existing, '/');
        if (!slash) {
            snprintf(existing, sizeof(existing), ".");
        } else if (slash == existing) {
            existing[1] = '\0';
        } else {
            *slash = '\0';
        }
        if ((strcmp(existing, ".") == 0 || strcmp(existing, "/") == 0) &&
            statvfs(existing, &fs) < 0) return -1;
    }
    snapshot->mounted = 1;
    snapshot->total_bytes = (uint64_t)fs.f_blocks * (uint64_t)fs.f_frsize;
    snapshot->available_bytes = (uint64_t)fs.f_bavail * (uint64_t)fs.f_frsize;
    snprintf(snapshot->mount_point, sizeof(snapshot->mount_point), "%s", path);
    return 1;
}

int recording_storage_eject_sdcard(char *mount_point,
                                   size_t mount_point_size)
{
    char target[RECORDING_STORAGE_PATH_MAX];
    int status = recording_storage_sdcard_status(target, sizeof(target));

    if (status <= 0) return status == 0 ? RECORDING_STORAGE_UNAVAILABLE : -1;
    if (copy_directory(mount_point, mount_point_size, target) < 0) return -1;
    sync();
    return umount2(target, 0) == 0 ? 0 : -1;
}
