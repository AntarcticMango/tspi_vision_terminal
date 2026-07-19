#ifndef RECORDING_STORAGE_H
#define RECORDING_STORAGE_H

#include <stddef.h>
#include <stdint.h>

#define RECORDING_STORAGE_PATH_MAX 512
#define RECORDING_STORAGE_UNKNOWN (-2)
#define RECORDING_STORAGE_UNAVAILABLE (-3)

/*
 * 将网页使用的受控目标名解析为录像目录。
 * 支持 auto、sdcard、userdata、local；auto 按上述后三者的顺序选择。
 */
int recording_storage_resolve(const char *target_id,
                              char *directory, size_t directory_size);

/* 使用指定的 mountinfo/sysfs 路径解析，便于平台适配和无特权单元测试。 */
int recording_storage_resolve_with_paths(const char *target_id,
                                         const char *mountinfo_path,
                                         const char *sys_class_block_path,
                                         char *directory,
                                         size_t directory_size);

/* 开始录像前重新确认受管挂载点仍在线且可写。 */
int recording_storage_validate_directory(const char *directory);

/* 查询当前外置 SD 卡；返回 1 表示存在，0 表示未挂载。 */
int recording_storage_sdcard_status(char *mount_point,
                                    size_t mount_point_size);

typedef struct recording_storage_status {
    int mounted;
    uint64_t total_bytes;
    uint64_t available_bytes;
    char mount_point[RECORDING_STORAGE_PATH_MAX];
} recording_storage_status_t;

int recording_storage_sdcard_snapshot(recording_storage_status_t *snapshot);
/* 查询任意录像目录所在文件系统的容量。目录必须存在。 */
int recording_storage_path_snapshot(const char *path,
                                    recording_storage_status_t *snapshot);

/* 安全卸载当前识别到的外置 SD 卡；失败时返回负值并保留 errno。 */
int recording_storage_eject_sdcard(char *mount_point,
                                   size_t mount_point_size);

#endif
