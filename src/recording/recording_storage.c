#include "recording/recording_storage.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>

#include "common/logger.h"

#define PROC_MOUNTINFO_PATH "/proc/self/mountinfo"
#define SYS_CLASS_BLOCK_PATH "/sys/class/block"
#define DEFAULT_SD_MOUNT_POINT "/media/sdcard0"
#define USERDATA_MOUNT_POINT "/userdata"
#define USERDATA_RECORD_DIRECTORY "/userdata/recordings"
#define LOCAL_RECORD_DIRECTORY "./recordings"
#define MOUNT_MAX 128

typedef struct storage_mount {
    char source[256];
    char target[RECORDING_STORAGE_PATH_MAX];
    char fs_type[32];
    int writable;
} storage_mount_t;

static const char *const protected_partlabels[] = {
    "uboot", "misc", "boot", "recovery", "backup", "system_a",
    "system_b", "oem", "userdata",
};

/* 串行化本进程内的 mount/unmount，避免控制线程并发改变同一挂载点。 */
static pthread_mutex_t storage_operation_mutex = PTHREAD_MUTEX_INITIALIZER;

static int copy_string(char *output, size_t output_size, const char *value)
{
    int length;
    if (!output || output_size == 0 || !value) return -1;
    length = snprintf(output, output_size, "%s", value);
    return length >= 0 && (size_t)length < output_size ? 0 : -1;
}

static int path_has_prefix(const char *path, const char *prefix)
{
    size_t prefix_length;
    if (!path || !prefix) return 0;
    prefix_length = strlen(prefix);
    if (prefix_length == 1 && prefix[0] == '/') return path[0] == '/';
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

static int read_mounts(const char *mountinfo_path,
                       storage_mount_t *mounts, size_t capacity)
{
    FILE *file = fopen(mountinfo_path, "r");
    char line[2048];
    size_t count = 0;

    if (!file) return -1;
    while (count < capacity && fgets(line, sizeof(line), file)) {
        char *separator = strstr(line, " - ");
        char *fields[8];
        char *token;
        char *save = NULL;
        size_t field_count = 0;
        char source[256];
        char fs_type[32];

        if (!separator) continue;
        *separator = '\0';
        token = strtok_r(line, " ", &save);
        while (token && field_count < sizeof(fields) / sizeof(fields[0])) {
            fields[field_count++] = token;
            token = strtok_r(NULL, " ", &save);
        }
        /* id parent major:minor root mount-point mount-options ... */
        if (field_count < 6) continue;
        if (sscanf(separator + 3, "%31s %255s", fs_type, source) != 2) {
            continue;
        }

        copy_string(mounts[count].source, sizeof(mounts[count].source), source);
        copy_string(mounts[count].target, sizeof(mounts[count].target),
                    fields[4]);
        copy_string(mounts[count].fs_type, sizeof(mounts[count].fs_type),
                    fs_type);
        mountinfo_unescape(mounts[count].source);
        mountinfo_unescape(mounts[count].target);
        mounts[count].writable = mount_option_present(fields[5], "rw");
        count++;
    }
    if (ferror(file)) {
        fclose(file);
        return -1;
    }
    fclose(file);
    return (int)count;
}

static int read_text_file(const char *path, char *value, size_t value_size)
{
    FILE *file;
    size_t length;
    if (!path || !value || value_size == 0) return -1;
    file = fopen(path, "r");
    if (!file) return -1;
    if (!fgets(value, (int)value_size, file)) {
        fclose(file);
        return -1;
    }
    fclose(file);
    length = strlen(value);
    while (length > 0 && isspace((unsigned char)value[length - 1])) {
        value[--length] = '\0';
    }
    return length > 0 ? 0 : -1;
}

static int read_sys_attr(const char *sys_path, const char *device,
                         const char *attribute, char *value,
                         size_t value_size)
{
    char path[PATH_MAX];
    if (snprintf(path, sizeof(path), "%s/%s/%s", sys_path, device,
                 attribute) >= (int)sizeof(path)) return -1;
    return read_text_file(path, value, value_size);
}

static int is_mmc_whole_name(const char *name)
{
    const char *cursor;
    if (!name || strncmp(name, "mmcblk", 6) != 0) return 0;
    cursor = name + 6;
    if (!isdigit((unsigned char)*cursor)) return 0;
    while (isdigit((unsigned char)*cursor)) cursor++;
    return *cursor == '\0';
}

static int mmc_names_from_source(const char *source, char *parent,
                                 size_t parent_size, char *partition,
                                 size_t partition_size, int *has_partition)
{
    char resolved[PATH_MAX];
    const char *effective = source;
    const char *name;
    const char *number;
    const char *cursor;
    size_t parent_length;

    if (!source || !parent || !partition || !has_partition) return 0;
    if (realpath(source, resolved)) effective = resolved;
    name = strrchr(effective, '/');
    name = name ? name + 1 : effective;
    if (strncmp(name, "mmcblk", 6) != 0) return 0;
    number = name + 6;
    if (!isdigit((unsigned char)*number)) return 0;
    cursor = number;
    while (isdigit((unsigned char)*cursor)) cursor++;
    parent_length = (size_t)(cursor - name);
    *has_partition = 0;
    if (*cursor != '\0') {
        if (*cursor++ != 'p' || !isdigit((unsigned char)*cursor)) return 0;
        while (isdigit((unsigned char)*cursor)) cursor++;
        if (*cursor != '\0') return 0;
        *has_partition = 1;
    }
    if (parent_length + 1 > parent_size || strlen(name) + 1 > partition_size) {
        return 0;
    }
    memcpy(parent, name, parent_length);
    parent[parent_length] = '\0';
    copy_string(partition, partition_size, name);
    return 1;
}

static int read_uevent_value(const char *sys_path, const char *partition,
                             const char *key, char *value, size_t value_size)
{
    char path[PATH_MAX];
    char line[512];
    FILE *file;
    size_t key_length = strlen(key);

    if (snprintf(path, sizeof(path), "%s/%s/uevent", sys_path, partition) >=
        (int)sizeof(path)) return -1;
    file = fopen(path, "r");
    if (!file) return -1;
    while (fgets(line, sizeof(line), file)) {
        size_t length;
        if (strncmp(line, key, key_length) != 0 || line[key_length] != '=') {
            continue;
        }
        copy_string(value, value_size, line + key_length + 1);
        length = strlen(value);
        while (length > 0 && isspace((unsigned char)value[length - 1])) {
            value[--length] = '\0';
        }
        fclose(file);
        return 0;
    }
    fclose(file);
    return -1;
}

static int partlabel_is_protected(const char *partlabel)
{
    size_t i;
    if (!partlabel || !partlabel[0]) return 0;
    for (i = 0; i < sizeof(protected_partlabels) /
                         sizeof(protected_partlabels[0]); i++) {
        if (strcasecmp(partlabel, protected_partlabels[i]) == 0) return 1;
    }
    return 0;
}

static int load_device_info(const char *sys_path, const char *parent,
                            const char *partition, storage_device_info_t *info)
{
    char removable[16];
    char partition_number[16];
    char sectors[64];
    char *end = NULL;
    unsigned long long sector_count;

    if (!sys_path || !is_mmc_whole_name(parent) || !info) return -1;
    memset(info, 0, sizeof(*info));
    if (read_sys_attr(sys_path, parent, "device/type", info->card_type,
                      sizeof(info->card_type)) < 0) {
        return -1;
    }
    /*
     * Linux MMC block devices may intentionally expose removable=0 even for
     * a hot-pluggable SD card because their block device disappears together
     * with the media.  Keep the attribute for diagnostics, but use the MMC
     * card type as the identity discriminator (SD versus the onboard MMC).
     */
    info->removable =
        read_sys_attr(sys_path, parent, "removable", removable,
                      sizeof(removable)) == 0 &&
        strcmp(removable, "1") == 0;
    info->is_external_sd = strcmp(info->card_type, "SD") == 0;
    (void)read_sys_attr(sys_path, parent, "device/cid", info->cid,
                        sizeof(info->cid));
    (void)read_sys_attr(sys_path, parent, "device/name", info->device_name,
                        sizeof(info->device_name));
    if (read_sys_attr(sys_path, parent, "size", sectors,
                      sizeof(sectors)) == 0) {
        errno = 0;
        sector_count = strtoull(sectors, &end, 10);
        if (!errno && end && *end == '\0' &&
            sector_count <= UINT64_MAX / 512U) {
            info->capacity_bytes = (uint64_t)sector_count * 512U;
        }
    }
    snprintf(info->block_device, sizeof(info->block_device), "/dev/%s",
             parent);
    if (partition && partition[0]) {
        /* stale mountinfo must not keep a vanished partition eligible. */
        if (read_sys_attr(sys_path, partition, "partition", partition_number,
                          sizeof(partition_number)) < 0) return -1;
        snprintf(info->partition_device, sizeof(info->partition_device),
                 "/dev/%s", partition);
        (void)read_uevent_value(sys_path, partition, "PARTNAME",
                                info->partlabel, sizeof(info->partlabel));
        (void)read_uevent_value(sys_path, partition, "PARTUUID",
                                info->partuuid, sizeof(info->partuuid));
    }
    return 0;
}

static int mount_is_usable(const storage_mount_t *mount)
{
    return mount && mount->writable && access(mount->target, W_OK) == 0;
}

static int mount_to_external_sd_info(const storage_mount_t *mount,
                                     const char *sys_path,
                                     storage_device_info_t *info)
{
    char parent[64];
    char partition[64];
    int has_partition;

    if (!mount || !mount_is_usable(mount) ||
        strcmp(mount->target, "/") == 0 ||
        strcmp(mount->target, USERDATA_MOUNT_POINT) == 0 ||
        !mmc_names_from_source(mount->source, parent, sizeof(parent),
                               partition, sizeof(partition),
                               &has_partition) || !has_partition ||
        load_device_info(sys_path, parent, partition, info) < 0 ||
        !info->is_external_sd || partlabel_is_protected(info->partlabel)) {
        return 0;
    }
    copy_string(info->partition_device, sizeof(info->partition_device),
                mount->source);
    copy_string(info->mount_point, sizeof(info->mount_point), mount->target);
    copy_string(info->fs_type, sizeof(info->fs_type), mount->fs_type);
    info->mounted = true;
    info->writable = true;
    return 1;
}

static const storage_mount_t *find_mount_at(storage_mount_t *mounts,
                                             int count,
                                             const char *target)
{
    int i;
    for (i = 0; i < count; i++) {
        if (strcmp(mounts[i].target, target) == 0) return &mounts[i];
    }
    return NULL;
}

static const storage_mount_t *find_mount_for_path(storage_mount_t *mounts,
                                                   int count,
                                                   const char *path)
{
    const storage_mount_t *best = NULL;
    size_t best_length = 0;
    int i;
    for (i = 0; i < count; i++) {
        size_t length = strlen(mounts[i].target);
        if (length >= best_length && path_has_prefix(path, mounts[i].target)) {
            best = &mounts[i];
            best_length = length;
        }
    }
    return best;
}

static int find_unique_external_sd_mount(storage_mount_t *mounts, int count,
                                         const char *sys_path,
                                         storage_device_info_t *selected)
{
    int matches = 0;
    int i;
    for (i = 0; i < count; i++) {
        storage_device_info_t candidate;
        if (mount_to_external_sd_info(&mounts[i], sys_path, &candidate)) {
            matches++;
            if (selected) *selected = candidate;
        }
    }
    if (matches > 1) {
        LOG_ERROR("storage: refusing ambiguous SD selection: %d writable "
                  "external SD mounts\n", matches);
        errno = EBUSY;
        return -1;
    }
    return matches;
}

static void log_storage_device(const char *operation, const char *result,
                               const storage_device_info_t *info)
{
    LOG_INFO("storage: operation=%s result=%s block=%s partition=%s "
             "type=%s removable=%d cid=%s name=%s partlabel=%s "
             "partuuid=%s capacity=%llu mount=%s fs=%s writable=%d "
             "reason=card_type_SD\n",
             operation, result,
             info->block_device[0] ? info->block_device : "-",
             info->partition_device[0] ? info->partition_device : "-",
             info->card_type[0] ? info->card_type : "-",
             info->removable ? 1 : 0, info->cid[0] ? info->cid : "-",
             info->device_name[0] ? info->device_name : "-",
             info->partlabel[0] ? info->partlabel : "-",
             info->partuuid[0] ? info->partuuid : "-",
             (unsigned long long)info->capacity_bytes,
             info->mount_point[0] ? info->mount_point : "-",
             info->fs_type[0] ? info->fs_type : "-",
             info->writable ? 1 : 0);
}

int storage_detect_external_sd_with_paths(storage_device_info_t *info,
                                          const char *mountinfo_path,
                                          const char *sys_class_block_path)
{
    DIR *directory;
    struct dirent *entry;
    storage_device_info_t selected;
    char selected_parent[64] = "";
    int candidates = 0;
    storage_mount_t mounts[MOUNT_MAX];
    int mount_count;
    int mounted_matches = 0;
    int partition_matches = 0;
    char selected_partition[64] = "";

    if (!info || !mountinfo_path || !sys_class_block_path) return -1;
    memset(info, 0, sizeof(*info));
    directory = opendir(sys_class_block_path);
    if (!directory) return -1;
    while ((entry = readdir(directory)) != NULL) {
        storage_device_info_t candidate;
        if (!is_mmc_whole_name(entry->d_name) ||
            load_device_info(sys_class_block_path, entry->d_name, NULL,
                             &candidate) < 0 ||
            !candidate.is_external_sd) {
            continue;
        }
        candidates++;
        selected = candidate;
        copy_string(selected_parent, sizeof(selected_parent), entry->d_name);
    }
    closedir(directory);
    if (candidates == 0) return 0;
    if (candidates != 1) {
        LOG_ERROR("storage: refusing ambiguous SD detection: %d devices match "
                  "type=SD\n", candidates);
        errno = EBUSY;
        return -1;
    }

    mount_count = read_mounts(mountinfo_path, mounts, MOUNT_MAX);
    if (mount_count < 0) return -1;
    for (int i = 0; i < mount_count; i++) {
        storage_device_info_t mounted;
        if (mount_to_external_sd_info(&mounts[i], sys_class_block_path,
                                      &mounted) &&
            strcmp(mounted.block_device, selected.block_device) == 0) {
            mounted_matches++;
            selected = mounted;
        }
    }
    if (mounted_matches > 1) {
        LOG_ERROR("storage: refusing SD with multiple writable mounted "
                  "partitions: %s\n", selected.block_device);
        errno = EBUSY;
        return -1;
    }

    if (mounted_matches == 0) {
        directory = opendir(sys_class_block_path);
        if (!directory) return -1;
        while ((entry = readdir(directory)) != NULL) {
            char parent[64];
            char partition[64];
            char partition_attr[PATH_MAX];
            int has_partition;
            storage_device_info_t partition_info;
            if (!mmc_names_from_source(entry->d_name, parent, sizeof(parent),
                                       partition, sizeof(partition),
                                       &has_partition) || !has_partition ||
                strcmp(parent, selected_parent) != 0 ||
                snprintf(partition_attr, sizeof(partition_attr), "%s/%s/partition",
                         sys_class_block_path, partition) >=
                    (int)sizeof(partition_attr) ||
                access(partition_attr, F_OK) != 0 ||
                load_device_info(sys_class_block_path, parent, partition,
                                 &partition_info) < 0 ||
                partlabel_is_protected(partition_info.partlabel)) {
                continue;
            }
            partition_matches++;
            copy_string(selected_partition, sizeof(selected_partition),
                        partition);
        }
        closedir(directory);
        if (partition_matches == 1 &&
            load_device_info(sys_class_block_path, selected_parent,
                             selected_partition, &selected) < 0) {
            return -1;
        }
        if (partition_matches > 1) {
            selected.partition_device[0] = '\0';
            LOG_WARN("storage: SD detected but partition choice is ambiguous; "
                     "mount/recording remains disabled: %s\n",
                     selected.block_device);
        }
    }
    *info = selected;
    log_storage_device("detect", "accepted", info);
    return 1;
}

int storage_detect_external_sd(storage_device_info_t *info)
{
    return storage_detect_external_sd_with_paths(
        info, PROC_MOUNTINFO_PATH, SYS_CLASS_BLOCK_PATH);
}

int storage_validate_external_sd_with_paths(
    const storage_device_info_t *info, const char *sys_class_block_path)
{
    char parent[64];
    char partition[64];
    int has_partition;
    storage_device_info_t current;

    if (!info || !sys_class_block_path || !info->block_device[0] ||
        !mmc_names_from_source(info->block_device, parent, sizeof(parent),
                               partition, sizeof(partition), &has_partition) ||
        has_partition) {
        return RECORDING_STORAGE_UNAVAILABLE;
    }
    partition[0] = '\0';
    if (info->partition_device[0]) {
        char partition_parent[64];
        if (!mmc_names_from_source(info->partition_device, partition_parent,
                                   sizeof(partition_parent), partition,
                                   sizeof(partition), &has_partition) ||
            !has_partition || strcmp(parent, partition_parent) != 0) {
            return RECORDING_STORAGE_UNAVAILABLE;
        }
    }
    if (load_device_info(sys_class_block_path, parent,
                         partition[0] ? partition : NULL, &current) < 0 ||
        !current.is_external_sd || partlabel_is_protected(current.partlabel) ||
        (info->cid[0] && strcmp(info->cid, current.cid) != 0)) {
        return RECORDING_STORAGE_UNAVAILABLE;
    }
    return 0;
}

int storage_validate_external_sd(const storage_device_info_t *info)
{
    return storage_validate_external_sd_with_paths(info,
                                                   SYS_CLASS_BLOCK_PATH);
}

int storage_verify_mount_target_with_paths(
    const storage_device_info_t *info, const char *mountinfo_path,
    const char *sys_class_block_path)
{
    storage_mount_t mounts[MOUNT_MAX];
    const storage_mount_t *mount;
    storage_device_info_t mounted;
    char expected_parent[64];
    char expected_partition[64];
    char mounted_parent[64];
    char mounted_partition[64];
    int expected_has_partition;
    int mounted_has_partition;
    int count;

    if (!info || !info->partition_device[0] || !info->mount_point[0] ||
        storage_validate_external_sd_with_paths(
            info, sys_class_block_path) < 0) {
        return RECORDING_STORAGE_UNAVAILABLE;
    }
    count = read_mounts(mountinfo_path, mounts, MOUNT_MAX);
    if (count < 0) return -1;
    mount = find_mount_at(mounts, count, info->mount_point);
    if (!mount || !mount_to_external_sd_info(mount, sys_class_block_path,
                                             &mounted) ||
        !mmc_names_from_source(info->partition_device, expected_parent,
                               sizeof(expected_parent), expected_partition,
                               sizeof(expected_partition),
                               &expected_has_partition) ||
        !mmc_names_from_source(mounted.partition_device, mounted_parent,
                               sizeof(mounted_parent), mounted_partition,
                               sizeof(mounted_partition),
                               &mounted_has_partition) ||
        !expected_has_partition || !mounted_has_partition ||
        strcmp(expected_partition, mounted_partition) != 0 ||
        strcmp(mounted.block_device, info->block_device) != 0 ||
        (info->cid[0] && strcmp(mounted.cid, info->cid) != 0)) {
        return RECORDING_STORAGE_UNAVAILABLE;
    }
    return 0;
}

int storage_verify_mount_target(const storage_device_info_t *info)
{
    return storage_verify_mount_target_with_paths(
        info, PROC_MOUNTINFO_PATH, SYS_CLASS_BLOCK_PATH);
}

bool storage_is_safe_record_path_with_paths(
    const char *path, const char *mountinfo_path,
    const char *sys_class_block_path)
{
    storage_mount_t mounts[MOUNT_MAX];
    const storage_mount_t *mount;
    storage_device_info_t info;
    int count;

    if (!path || path[0] != '/' || !mountinfo_path ||
        !sys_class_block_path) return false;
    count = read_mounts(mountinfo_path, mounts, MOUNT_MAX);
    if (count < 0) return false;
    mount = find_mount_for_path(mounts, count, path);
    return mount && mount_to_external_sd_info(mount, sys_class_block_path,
                                               &info);
}

bool storage_is_safe_record_path(const char *path)
{
    return storage_is_safe_record_path_with_paths(
        path, PROC_MOUNTINFO_PATH, SYS_CLASS_BLOCK_PATH);
}

void recording_storage_guard_reset(recording_storage_guard_t *guard)
{
    if (!guard) return;
    pthread_mutex_lock(&guard->mutex);
    guard->pinned = false;
    guard->directory[0] = '\0';
    memset(&guard->device, 0, sizeof(guard->device));
    pthread_mutex_unlock(&guard->mutex);
}

static int same_optional_identity(const char *expected, const char *current)
{
    return !expected[0] || (current[0] && strcmp(expected, current) == 0);
}

int recording_storage_guard_validate_with_paths(
    recording_storage_guard_t *guard, const char *directory,
    const char *mountinfo_path, const char *sys_class_block_path)
{
    storage_mount_t mounts[MOUNT_MAX];
    const storage_mount_t *mount = NULL;
    storage_device_info_t current;
    int count;
    int external = 0;
    int result = 0;

    if (!guard || !directory ||
        recording_storage_validate_directory_with_paths(
            directory, mountinfo_path, sys_class_block_path) < 0) {
        return RECORDING_STORAGE_UNAVAILABLE;
    }
    memset(&current, 0, sizeof(current));
    if (directory[0] == '/') {
        count = read_mounts(mountinfo_path, mounts, MOUNT_MAX);
        if (count < 0) return RECORDING_STORAGE_UNAVAILABLE;
        mount = find_mount_for_path(mounts, count, directory);
        if (!mount) return RECORDING_STORAGE_UNAVAILABLE;
        external = mount_to_external_sd_info(
            mount, sys_class_block_path, &current);
        if (!external && strcmp(mount->target, USERDATA_MOUNT_POINT) != 0) {
            return RECORDING_STORAGE_UNAVAILABLE;
        }
        if (!external) {
            copy_string(current.mount_point, sizeof(current.mount_point),
                        mount->target);
            copy_string(current.partition_device,
                        sizeof(current.partition_device), mount->source);
            copy_string(current.fs_type, sizeof(current.fs_type),
                        mount->fs_type);
            current.mounted = true;
            current.writable = mount->writable;
        }
    }

    pthread_mutex_lock(&guard->mutex);
    if (!guard->pinned) {
        copy_string(guard->directory, sizeof(guard->directory), directory);
        guard->device = current;
        guard->pinned = true;
    } else if (strcmp(guard->directory, directory) != 0 ||
               strcmp(guard->device.block_device,
                      current.block_device) != 0 ||
               strcmp(guard->device.partition_device,
                      current.partition_device) != 0 ||
               strcmp(guard->device.mount_point, current.mount_point) != 0 ||
               strcmp(guard->device.fs_type, current.fs_type) != 0 ||
               !same_optional_identity(guard->device.cid, current.cid) ||
               !same_optional_identity(guard->device.partuuid,
                                       current.partuuid)) {
        result = RECORDING_STORAGE_UNAVAILABLE;
    }
    pthread_mutex_unlock(&guard->mutex);
    if (result < 0) {
        LOG_ERROR("storage: recording guard rejected changed mount identity: "
                  "directory=%s block=%s partition=%s cid=%s partuuid=%s\n",
                  directory,
                  current.block_device[0] ? current.block_device : "-",
                  current.partition_device[0]
                      ? current.partition_device : "-",
                  current.cid[0] ? current.cid : "-",
                  current.partuuid[0] ? current.partuuid : "-");
    }
    return result;
}

int recording_storage_guard_validate(recording_storage_guard_t *guard,
                                     const char *directory)
{
    return recording_storage_guard_validate_with_paths(
        guard, directory, PROC_MOUNTINFO_PATH, SYS_CLASS_BLOCK_PATH);
}

static int fs_type_is_supported(const char *fs_type)
{
    return fs_type &&
           (strcmp(fs_type, "vfat") == 0 || strcmp(fs_type, "exfat") == 0 ||
            strcmp(fs_type, "ext4") == 0 || strcmp(fs_type, "f2fs") == 0);
}

static int mount_external_sd_locked(storage_device_info_t *info)
{
    struct stat st;
    storage_mount_t mounts[MOUNT_MAX];
    const storage_mount_t *existing;
    int count;

    if (!info || !info->partition_device[0] ||
        !fs_type_is_supported(info->fs_type) ||
        storage_validate_external_sd(info) < 0) {
        errno = EPERM;
        return -1;
    }
    if (!info->mount_point[0]) {
        copy_string(info->mount_point, sizeof(info->mount_point),
                    DEFAULT_SD_MOUNT_POINT);
    }
    if (strcmp(info->mount_point, DEFAULT_SD_MOUNT_POINT) != 0) {
        LOG_ERROR("storage: refusing mount outside managed mount point: %s\n",
                  info->mount_point);
        errno = EPERM;
        return -1;
    }
    count = read_mounts(PROC_MOUNTINFO_PATH, mounts, MOUNT_MAX);
    if (count < 0) return -1;
    existing = find_mount_at(mounts, count, info->mount_point);
    if (existing) {
        if (storage_verify_mount_target(info) == 0) return 0;
        errno = EBUSY;
        return -1;
    }
    if (mkdir(info->mount_point, 0755) < 0 &&
        (errno != EEXIST || stat(info->mount_point, &st) < 0 ||
         !S_ISDIR(st.st_mode))) {
        return -1;
    }
    log_storage_device("mount", "requested", info);
    if (mount(info->partition_device, info->mount_point, info->fs_type,
              MS_NODEV | MS_NOSUID | MS_NOEXEC, NULL) < 0) {
        log_storage_device("mount", "failed", info);
        return -1;
    }
    info->mounted = true;
    info->writable = true;
    if (storage_verify_mount_target(info) < 0) {
        int saved_errno = errno ? errno : EPERM;
        (void)umount2(info->mount_point, 0);
        info->mounted = false;
        info->writable = false;
        errno = saved_errno;
        log_storage_device("mount", "post_validation_failed", info);
        return -1;
    }
    log_storage_device("mount", "success", info);
    return 0;
}

int storage_mount_external_sd(storage_device_info_t *info)
{
    int result;
    pthread_mutex_lock(&storage_operation_mutex);
    result = mount_external_sd_locked(info);
    pthread_mutex_unlock(&storage_operation_mutex);
    return result;
}

static int unmount_external_sd_locked(storage_device_info_t *info)
{
    if (!info || storage_verify_mount_target(info) < 0) {
        errno = EPERM;
        return -1;
    }
    log_storage_device("unmount", "requested", info);
    sync();
    if (umount2(info->mount_point, 0) < 0) {
        log_storage_device("unmount", "failed", info);
        return -1;
    }
    info->mounted = false;
    info->writable = false;
    log_storage_device("unmount", "success", info);
    return 0;
}

int storage_unmount_external_sd(storage_device_info_t *info)
{
    int result;
    pthread_mutex_lock(&storage_operation_mutex);
    result = unmount_external_sd_locked(info);
    pthread_mutex_unlock(&storage_operation_mutex);
    return result;
}

static int copy_record_directory(char *directory, size_t directory_size,
                                 const char *mount_point)
{
    int length;
    if (!directory || directory_size == 0) return -1;
    length = snprintf(directory, directory_size, "%s/recordings", mount_point);
    return length >= 0 && (size_t)length < directory_size ? 0 : -1;
}

int recording_storage_resolve_with_paths(const char *target_id,
                                         const char *mountinfo_path,
                                         const char *sys_class_block_path,
                                         char *directory,
                                         size_t directory_size)
{
    storage_mount_t mounts[MOUNT_MAX];
    storage_device_info_t sd;
    const storage_mount_t *userdata;
    int count;
    int sd_status;

    if (!target_id || !target_id[0]) return RECORDING_STORAGE_UNKNOWN;
    if (strcmp(target_id, "local") == 0) {
        return access(".", W_OK) == 0
                   ? copy_string(directory, directory_size,
                                 LOCAL_RECORD_DIRECTORY)
                   : RECORDING_STORAGE_UNAVAILABLE;
    }
    count = read_mounts(mountinfo_path, mounts, MOUNT_MAX);
    if (count < 0) return RECORDING_STORAGE_UNAVAILABLE;
    sd_status = find_unique_external_sd_mount(mounts, count,
                                               sys_class_block_path, &sd);
    userdata = find_mount_at(mounts, count, USERDATA_MOUNT_POINT);

    if (strcmp(target_id, "sdcard") == 0 ||
        strcmp(target_id, "auto") == 0) {
        if (sd_status != 1) {
            LOG_WARN("storage: operation=select result=refused target=%s "
                     "reason=no_unique_verified_external_sd\n", target_id);
            return RECORDING_STORAGE_UNAVAILABLE;
        }
        log_storage_device("select", "accepted", &sd);
        return copy_record_directory(directory, directory_size, sd.mount_point);
    }
    if (strcmp(target_id, "userdata") == 0) {
        return userdata && mount_is_usable(userdata)
                   ? copy_string(directory, directory_size,
                                 USERDATA_RECORD_DIRECTORY)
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

int recording_storage_validate_directory_with_paths(
    const char *directory, const char *mountinfo_path,
    const char *sys_class_block_path)
{
    storage_mount_t mounts[MOUNT_MAX];
    const storage_mount_t *mount;
    storage_device_info_t sd;
    int count;

    if (!directory || !directory[0]) return RECORDING_STORAGE_UNAVAILABLE;
    /* 相对路径只可能来自显式 local/custom 配置，从不作为 SD 失败回退。 */
    if (directory[0] != '/') {
        return access(".", W_OK) == 0 ? 0 : RECORDING_STORAGE_UNAVAILABLE;
    }
    count = read_mounts(mountinfo_path, mounts, MOUNT_MAX);
    if (count < 0) return RECORDING_STORAGE_UNAVAILABLE;
    mount = find_mount_for_path(mounts, count, directory);
    if (!mount || strcmp(mount->target, "/") == 0 ||
        !mount_is_usable(mount)) {
        return RECORDING_STORAGE_UNAVAILABLE;
    }
    /* /userdata 仅允许显式选择，不参与 auto，也不由 SD 身份逻辑管理。 */
    if (strcmp(mount->target, USERDATA_MOUNT_POINT) == 0 &&
        path_has_prefix(directory, USERDATA_MOUNT_POINT)) {
        return 0;
    }
    return mount_to_external_sd_info(mount, sys_class_block_path, &sd)
               ? 0 : RECORDING_STORAGE_UNAVAILABLE;
}

int recording_storage_validate_directory(const char *directory)
{
    return recording_storage_validate_directory_with_paths(
        directory, PROC_MOUNTINFO_PATH, SYS_CLASS_BLOCK_PATH);
}

int recording_storage_sdcard_status(char *mount_point,
                                    size_t mount_point_size)
{
    storage_mount_t mounts[MOUNT_MAX];
    storage_device_info_t sd;
    int count = read_mounts(PROC_MOUNTINFO_PATH, mounts, MOUNT_MAX);
    int status;

    if (count < 0) return -1;
    status = find_unique_external_sd_mount(mounts, count,
                                           SYS_CLASS_BLOCK_PATH, &sd);
    if (status <= 0) {
        if (mount_point && mount_point_size) mount_point[0] = '\0';
        return status;
    }
    return copy_string(mount_point, mount_point_size, sd.mount_point) == 0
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
    if (!path || !path[0] || !snapshot ||
        recording_storage_validate_directory(path) < 0) return -1;
    memset(snapshot, 0, sizeof(*snapshot));
    if (copy_string(existing, sizeof(existing), path) < 0) return -1;
    while (statvfs(existing, &fs) < 0) {
        char *slash;
        if (errno != ENOENT) return -1;
        slash = strrchr(existing, '/');
        if (!slash) {
            copy_string(existing, sizeof(existing), ".");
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
    copy_string(snapshot->mount_point, sizeof(snapshot->mount_point), path);
    return 1;
}

int recording_storage_policy_load(const char *path,
                                  recording_storage_policy_config_t *config)
{
    FILE *file;
    int version;
    int policy;
    unsigned long long minimum;
    int ch;

    if (!path || !path[0] || !config) return -1;
    file = fopen(path, "r");
    if (!file) return errno == ENOENT ? 0 : -1;
    if (fscanf(file, "version=%d\nfull_policy=%d\nminimum_free_bytes=%llu",
               &version, &policy, &minimum) != 3 || version != 1 ||
        (policy != 0 && policy != 1)) {
        fclose(file);
        return -1;
    }
    do ch = fgetc(file); while (ch != EOF && isspace((unsigned char)ch));
    if (ch != EOF) {
        fclose(file);
        return -1;
    }
    if (fclose(file) != 0) return -1;
    config->full_policy = policy;
    config->minimum_free_bytes = (uint64_t)minimum;
    return 1;
}

int recording_storage_policy_save(const char *path,
                                  const recording_storage_policy_config_t *config)
{
    char temporary[RECORDING_STORAGE_PATH_MAX + 48];
    char contents[160];
    int fd;
    int length;
    ssize_t written = 0;

    if (!path || !path[0] || !config ||
        (config->full_policy != 0 && config->full_policy != 1) ||
        snprintf(temporary, sizeof(temporary), "%s.tmp.%ld", path,
                 (long)getpid()) >= (int)sizeof(temporary)) return -1;
    length = snprintf(contents, sizeof(contents),
                      "version=1\nfull_policy=%d\nminimum_free_bytes=%llu\n",
                      config->full_policy,
                      (unsigned long long)config->minimum_free_bytes);
    if (length < 0 || (size_t)length >= sizeof(contents)) return -1;
    fd = open(temporary, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0) return -1;
    while (written < length) {
        ssize_t result = write(fd, contents + written,
                               (size_t)(length - written));
        if (result < 0) {
            if (errno == EINTR) continue;
            close(fd);
            unlink(temporary);
            return -1;
        }
        written += result;
    }
    if (fsync(fd) < 0) {
        int saved_errno = errno;
        close(fd);
        unlink(temporary);
        errno = saved_errno;
        return -1;
    }
    if (close(fd) < 0 || rename(temporary, path) < 0) {
        int saved_errno = errno;
        unlink(temporary);
        errno = saved_errno;
        return -1;
    }
    {
        char directory[RECORDING_STORAGE_PATH_MAX];
        char *slash;
        int directory_fd;
        copy_string(directory, sizeof(directory), path);
        slash = strrchr(directory, '/');
        if (!slash) {
            copy_string(directory, sizeof(directory), ".");
        } else if (slash == directory) {
            directory[1] = '\0';
        } else {
            *slash = '\0';
        }
        directory_fd = open(directory, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (directory_fd >= 0) {
            if (fsync(directory_fd) < 0 && errno != EINVAL) {
                int saved_errno = errno;
                close(directory_fd);
                errno = saved_errno;
                return -1;
            }
            close(directory_fd);
        }
    }
    return 0;
}

int recording_storage_eject_sdcard(char *mount_point,
                                   size_t mount_point_size)
{
    storage_device_info_t info;
    int status = storage_detect_external_sd(&info);

    if (status <= 0 || !info.mounted) {
        return status == 0 ? RECORDING_STORAGE_UNAVAILABLE : -1;
    }
    if (copy_string(mount_point, mount_point_size, info.mount_point) < 0) {
        return -1;
    }
    return storage_unmount_external_sd(&info);
}
