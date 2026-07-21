#ifndef RECORDING_STORAGE_H
#define RECORDING_STORAGE_H

#include <stdbool.h>
#include <pthread.h>
#include <stddef.h>
#include <stdint.h>

#define RECORDING_STORAGE_PATH_MAX 512
#define RECORDING_STORAGE_UNKNOWN (-2)
#define RECORDING_STORAGE_UNAVAILABLE (-3)

typedef struct storage_device_info {
    char block_device[128];
    char partition_device[128];
    char mount_point[RECORDING_STORAGE_PATH_MAX];
    char fs_type[32];
    char card_type[16];
    char cid[64];
    char device_name[64];
    char partlabel[64];
    char partuuid[64];
    uint64_t capacity_bytes;
    bool removable;
    bool mounted;
    bool writable;
    bool is_external_sd;
} storage_device_info_t;

typedef struct recording_storage_guard {
    pthread_mutex_t mutex;
    bool pinned;
    char directory[RECORDING_STORAGE_PATH_MAX];
    storage_device_info_t device;
} recording_storage_guard_t;

#define RECORDING_STORAGE_GUARD_INITIALIZER \
    { .mutex = PTHREAD_MUTEX_INITIALIZER }

/*
 * 只识别 sysfs 中 type=SD 的 MMC 设备；removable 仅作为诊断字段，因为
 * 部分 Linux MMC 驱动会对可热插拔 SD 固定报告 removable=0。
 * 返回 1=检测到唯一外置 SD，0=未检测到，负值=歧义或 I/O/参数错误。
 * 没有分区时仍可返回 1，但 partition_device 为空，绝不会自动格式化。
 */
int storage_detect_external_sd(storage_device_info_t *info);
int storage_detect_external_sd_with_paths(storage_device_info_t *info,
                                          const char *mountinfo_path,
                                          const char *sys_class_block_path);
int storage_validate_external_sd(const storage_device_info_t *info);
int storage_validate_external_sd_with_paths(
    const storage_device_info_t *info, const char *sys_class_block_path);

/* 挂载接口不做探测、分区或格式化；调用方必须提供已验证信息和文件系统类型。 */
int storage_mount_external_sd(storage_device_info_t *info);
int storage_unmount_external_sd(storage_device_info_t *info);
int storage_verify_mount_target(const storage_device_info_t *info);
int storage_verify_mount_target_with_paths(
    const storage_device_info_t *info, const char *mountinfo_path,
    const char *sys_class_block_path);
bool storage_is_safe_record_path(const char *path);
bool storage_is_safe_record_path_with_paths(
    const char *path, const char *mountinfo_path,
    const char *sys_class_block_path);

/* 将一次录像会话绑定到挂载源、CID 和 PARTUUID；reset 只应在未录像时调用。 */
void recording_storage_guard_reset(recording_storage_guard_t *guard);
int recording_storage_guard_validate(recording_storage_guard_t *guard,
                                     const char *directory);
int recording_storage_guard_validate_with_paths(
    recording_storage_guard_t *guard, const char *directory,
    const char *mountinfo_path, const char *sys_class_block_path);

/*
 * 将网页使用的受控目标名解析为录像目录。
 * 支持 auto、sdcard、userdata、local；auto 与 sdcard 都只选择外置 SD，
 * 不会在 SD 缺失或挂载失败时回退到内部存储。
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
int recording_storage_validate_directory_with_paths(
    const char *directory, const char *mountinfo_path,
    const char *sys_class_block_path);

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

typedef struct recording_storage_policy_config {
    int full_policy;
    uint64_t minimum_free_bytes;
} recording_storage_policy_config_t;

/* 返回 1=已加载，0=文件不存在，-1=格式或 I/O 错误。 */
int recording_storage_policy_load(const char *path,
                                  recording_storage_policy_config_t *config);
/* 使用临时文件和原子 rename 持久化配置。 */
int recording_storage_policy_save(const char *path,
                                  const recording_storage_policy_config_t *config);

/* 安全卸载当前识别到的外置 SD 卡；失败时返回负值并保留 errno。 */
int recording_storage_eject_sdcard(char *mount_point,
                                   size_t mount_point_size);

#endif
