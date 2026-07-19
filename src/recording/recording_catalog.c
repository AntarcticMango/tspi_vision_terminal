#include "recording/recording_catalog.h"
#include "common/utils.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "common/logger.h"

typedef enum recording_file_kind {
    RECORDING_FILE_INVALID,
    RECORDING_FILE_MP4,
    RECORDING_FILE_H264,
    RECORDING_FILE_MP4_PART,
    RECORDING_FILE_H264_PART,
} recording_file_kind_t;


static recording_file_kind_t classify_name(const char *name)
{
    size_t length;
    if (!name || strncmp(name, "record_", 7) != 0) {
        return RECORDING_FILE_INVALID;
    }
    length = strlen(name);
    if (length == 0 || length >= RECORDING_CATALOG_NAME_MAX) {
        return RECORDING_FILE_INVALID;
    }
    for (size_t i = 0; i < length; i++) {
        unsigned char ch = (unsigned char)name[i];
        if (!isalnum(ch) && ch != '_' && ch != '-' && ch != '.') {
            return RECORDING_FILE_INVALID;
        }
    }
    if (has_suffix(name, ".mp4.part")) return RECORDING_FILE_MP4_PART;
    if (has_suffix(name, ".h264.part")) return RECORDING_FILE_H264_PART;
    if (has_suffix(name, ".mp4")) return RECORDING_FILE_MP4;
    if (has_suffix(name, ".h264")) return RECORDING_FILE_H264;
    return RECORDING_FILE_INVALID;
}

static const char *path_basename(const char *path)
{
    const char *slash;
    if (!path) return "";
    slash = strrchr(path, '/');
    return slash ? slash + 1 : path;
}

static int compare_newest_first(const void *left, const void *right)
{
    const recording_catalog_entry_t *a = left;
    const recording_catalog_entry_t *b = right;
    if (a->modified_at_unix < b->modified_at_unix) return 1;
    if (a->modified_at_unix > b->modified_at_unix) return -1;
    return strcmp(b->name, a->name);
}

int recording_catalog_list(const char *directory,
                           const char *active_final_path,
                           recording_catalog_snapshot_t *snapshot)
{
    char active_part[RECORDING_CATALOG_NAME_MAX] = "";
    DIR *dir;
    struct dirent *entry;
    int directory_fd;

    if (!directory || !directory[0] || !snapshot) return -1;
    memset(snapshot, 0, sizeof(*snapshot));
    if (active_final_path && active_final_path[0]) {
        snprintf(active_part, sizeof(active_part), "%.154s.part",
                 path_basename(active_final_path));
    }
    directory_fd = open(directory, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (directory_fd < 0) return errno == ENOENT ? 0 : -1;
    dir = fdopendir(dup(directory_fd));
    if (!dir) {
        close(directory_fd);
        return -1;
    }

    while ((entry = readdir(dir)) != NULL) {
        recording_file_kind_t kind = classify_name(entry->d_name);
        recording_catalog_entry_t candidate = {0};
        recording_catalog_entry_t *entries;
        recording_catalog_entry_t *output;
        struct stat st;
        int *count;

        if (kind == RECORDING_FILE_INVALID ||
            strcmp(entry->d_name, active_part) == 0 ||
            fstatat(directory_fd, entry->d_name, &st,
                    AT_SYMLINK_NOFOLLOW) < 0 || !S_ISREG(st.st_mode)) {
            continue;
        }
        if (kind == RECORDING_FILE_MP4_PART ||
            kind == RECORDING_FILE_H264_PART) {
            count = &snapshot->abnormal_count;
            entries = snapshot->abnormal;
            candidate.recoverable = kind == RECORDING_FILE_MP4_PART;
        } else {
            count = &snapshot->file_count;
            entries = snapshot->files;
            candidate.playable = kind == RECORDING_FILE_MP4;
        }
        snprintf(candidate.name, sizeof(candidate.name), "%.159s",
                 entry->d_name);
        candidate.size_bytes = (uint64_t)st.st_size;
        candidate.modified_at_unix = (int64_t)st.st_mtime;

        if (*count < RECORDING_CATALOG_MAX_FILES) {
            output = &entries[(*count)++];
        } else {
            int oldest = 0;
            for (int i = 1; i < *count; i++) {
                if (entries[i].modified_at_unix <
                        entries[oldest].modified_at_unix ||
                    (entries[i].modified_at_unix ==
                         entries[oldest].modified_at_unix &&
                     strcmp(entries[i].name, entries[oldest].name) < 0)) {
                    oldest = i;
                }
            }
            if (candidate.modified_at_unix <
                    entries[oldest].modified_at_unix ||
                (candidate.modified_at_unix ==
                     entries[oldest].modified_at_unix &&
                 strcmp(candidate.name, entries[oldest].name) <= 0)) {
                continue;
            }
            output = &entries[oldest];
        }
        *output = candidate;
    }
    closedir(dir);
    close(directory_fd);
    qsort(snapshot->files, (size_t)snapshot->file_count,
          sizeof(snapshot->files[0]), compare_newest_first);
    qsort(snapshot->abnormal, (size_t)snapshot->abnormal_count,
          sizeof(snapshot->abnormal[0]), compare_newest_first);
    return 0;
}

int recording_catalog_open(const char *directory, const char *name,
                           int allow_part, int *file_fd,
                           uint64_t *size_bytes)
{
    recording_file_kind_t kind = classify_name(name);
    struct stat st;
    int directory_fd;
    int fd;

    if (!directory || !file_fd || kind == RECORDING_FILE_INVALID ||
        (!allow_part && (kind == RECORDING_FILE_MP4_PART ||
                         kind == RECORDING_FILE_H264_PART))) {
        return -1;
    }
    directory_fd = open(directory, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (directory_fd < 0) return -1;
    fd = openat(directory_fd, name, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    close(directory_fd);
    if (fd < 0) return -1;
    if (fstat(fd, &st) < 0 || !S_ISREG(st.st_mode)) {
        close(fd);
        return -1;
    }
    *file_fd = fd;
    if (size_bytes) *size_bytes = (uint64_t)st.st_size;
    return 0;
}

int recording_catalog_delete(const char *directory, const char *name)
{
    recording_file_kind_t kind = classify_name(name);
    struct stat st;
    int directory_fd;
    int result;

    if (!directory || kind == RECORDING_FILE_INVALID) return -1;
    directory_fd = open(directory, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (directory_fd < 0) return -1;
    if (fstatat(directory_fd, name, &st, AT_SYMLINK_NOFOLLOW) < 0 ||
        !S_ISREG(st.st_mode)) {
        close(directory_fd);
        return -1;
    }
    result = unlinkat(directory_fd, name, 0);
    close(directory_fd);
    return result;
}

int recording_catalog_delete_oldest(const char *directory)
{
    DIR *dir;
    struct dirent *entry;
    struct stat oldest_stat;
    char oldest_name[RECORDING_CATALOG_NAME_MAX] = "";
    int directory_fd;
    int result;

    if (!directory || !directory[0]) return -1;
    directory_fd = open(directory, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (directory_fd < 0) return -1;
    dir = fdopendir(dup(directory_fd));
    if (!dir) {
        close(directory_fd);
        return -1;
    }
    memset(&oldest_stat, 0, sizeof(oldest_stat));
    while ((entry = readdir(dir)) != NULL) {
        recording_file_kind_t kind = classify_name(entry->d_name);
        struct stat st;
        if ((kind != RECORDING_FILE_MP4 && kind != RECORDING_FILE_H264) ||
            fstatat(directory_fd, entry->d_name, &st,
                    AT_SYMLINK_NOFOLLOW) < 0 || !S_ISREG(st.st_mode)) continue;
        if (!oldest_name[0] || st.st_mtime < oldest_stat.st_mtime ||
            (st.st_mtime == oldest_stat.st_mtime &&
             strcmp(entry->d_name, oldest_name) < 0)) {
            oldest_stat = st;
            snprintf(oldest_name, sizeof(oldest_name), "%.159s",
                     entry->d_name);
        }
    }
    closedir(dir);
    if (!oldest_name[0]) {
        close(directory_fd);
        return 0;
    }
    result = unlinkat(directory_fd, oldest_name, 0);
    if (result == 0 && fsync(directory_fd) < 0 && errno != EINVAL) result = -1;
    close(directory_fd);
    if (result < 0) return -1;
    LOG_INFO("recording_catalog: deleted oldest recording %s\n", oldest_name);
    return 1;
}

static uint32_t read_u32(const uint8_t bytes[4])
{
    return ((uint32_t)bytes[0] << 24) | ((uint32_t)bytes[1] << 16) |
           ((uint32_t)bytes[2] << 8) | bytes[3];
}

static int recover_fragmented_mp4(int fd, off_t file_size)
{
    uint8_t header[8];
    off_t offset = 0;
    off_t safe_end = 0;
    int saw_ftyp = 0;
    int saw_moov = 0;
    int pending_moof = 0;

    while (offset + 8 <= file_size) {
        uint32_t box_size;
        if (pread(fd, header, sizeof(header), offset) != (ssize_t)sizeof(header)) {
            break;
        }
        box_size = read_u32(header);
        if (box_size < 8 || (off_t)box_size > file_size - offset) break;
        if (memcmp(header + 4, "ftyp", 4) == 0 && offset == 0) {
            saw_ftyp = 1;
        } else if (memcmp(header + 4, "moov", 4) == 0 && saw_ftyp) {
            saw_moov = 1;
        } else if (memcmp(header + 4, "moof", 4) == 0 && saw_moov) {
            pending_moof = 1;
        } else if (memcmp(header + 4, "mdat", 4) == 0 && pending_moof) {
            safe_end = offset + (off_t)box_size;
            pending_moof = 0;
        }
        offset += (off_t)box_size;
    }
    if (!saw_ftyp || !saw_moov || safe_end <= 0) return -1;
    if (ftruncate(fd, safe_end) < 0 || fsync(fd) < 0) return -1;
    return 0;
}

int recording_catalog_recover(const char *directory, const char *name,
                              char *recovered_name,
                              size_t recovered_name_size)
{
    recording_file_kind_t kind = classify_name(name);
    char target[RECORDING_CATALOG_NAME_MAX];
    struct stat st;
    int directory_fd;
    int fd;
    int result = -1;
    int recovered = 0;
    size_t name_length;

    if (!directory || kind != RECORDING_FILE_MP4_PART ||
        !recovered_name || recovered_name_size == 0) {
        return -1;
    }
    name_length = strlen(name);
    if (name_length <= 5 || name_length - 5 >= sizeof(target)) return -1;
    memcpy(target, name, name_length - 5);
    target[name_length - 5] = '\0';

    directory_fd = open(directory, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (directory_fd < 0) return -1;
    fd = openat(directory_fd, name, O_RDWR | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) {
        close(directory_fd);
        return -1;
    }
    if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode) &&
        recover_fragmented_mp4(fd, st.st_size) == 0) {
        recovered = 1;
    }
    if (close(fd) == 0) {
        fd = -1;
    } else {
        recovered = 0;
        fd = -1;
    }
    if (recovered) {
        errno = 0;
        if (fstatat(directory_fd, target, &st, AT_SYMLINK_NOFOLLOW) < 0 &&
            errno == ENOENT &&
            renameat(directory_fd, name, directory_fd, target) == 0) {
            snprintf(recovered_name, recovered_name_size, "%s", target);
            if (fsync(directory_fd) < 0 && errno != EINVAL) {
                LOG_WARN("recording_catalog: warning: cannot sync recovered file directory: %s\n",
                        strerror(errno));
            }
            result = 0;
        }
    }
    if (fd >= 0) close(fd);
    close(directory_fd);
    return result;
}
