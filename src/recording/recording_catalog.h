#ifndef RECORDING_CATALOG_H
#define RECORDING_CATALOG_H

#include <stddef.h>
#include <stdint.h>

#define RECORDING_CATALOG_MAX_FILES 256
#define RECORDING_CATALOG_NAME_MAX 160

typedef struct recording_catalog_entry {
    char name[RECORDING_CATALOG_NAME_MAX];
    uint64_t size_bytes;
    int64_t modified_at_unix;
    int playable;
    int recoverable;
} recording_catalog_entry_t;

typedef struct recording_catalog_snapshot {
    recording_catalog_entry_t files[RECORDING_CATALOG_MAX_FILES];
    int file_count;
    recording_catalog_entry_t abnormal[RECORDING_CATALOG_MAX_FILES];
    int abnormal_count;
} recording_catalog_snapshot_t;

int recording_catalog_list(const char *directory,
                           const char *active_final_path,
                           recording_catalog_snapshot_t *snapshot);

/* 打开受控录像文件；allow_part=0 时拒绝临时文件。 */
int recording_catalog_open(const char *directory, const char *name,
                           int allow_part, int *file_fd,
                           uint64_t *size_bytes);
int recording_catalog_delete(const char *directory, const char *name);
/* 删除目录中最旧的完整录像；返回 1=已删除，0=没有可删除文件，-1=失败。 */
int recording_catalog_delete_oldest(const char *directory);

/* 截断最后一个不完整 fragment，并将 .mp4.part 原子改名为 .mp4。 */
int recording_catalog_recover(const char *directory, const char *name,
                              char *recovered_name,
                              size_t recovered_name_size);

#endif
