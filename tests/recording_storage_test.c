#include "recording/recording_storage.h"

#include <assert.h>
#include <dirent.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static void write_text(const char *path, const char *text)
{
    FILE *file = fopen(path, "w");
    assert(file != NULL);
    assert(fputs(text, file) >= 0);
    assert(fclose(file) == 0);
}

static void write_text_atomic(const char *path, const char *text)
{
    char temporary[768];
    int length = snprintf(temporary, sizeof(temporary), "%s.tmp", path);
    assert(length >= 0 && (size_t)length < sizeof(temporary));
    write_text(temporary, text);
    assert(rename(temporary, path) == 0);
}

static void join_path(char *output, size_t output_size,
                      const char *directory, const char *name)
{
    int length = snprintf(output, output_size, "%s/%s", directory, name);
    assert(length >= 0 && (size_t)length < output_size);
}

static void make_directory(const char *path)
{
    assert(mkdir(path, 0700) == 0);
}

static void remove_tree(const char *path)
{
    DIR *directory = opendir(path);
    if (directory) {
        struct dirent *entry;
        while ((entry = readdir(directory)) != NULL) {
            char child[768];
            struct stat st;
            if (strcmp(entry->d_name, ".") == 0 ||
                strcmp(entry->d_name, "..") == 0) continue;
            join_path(child, sizeof(child), path, entry->d_name);
            assert(lstat(child, &st) == 0);
            if (S_ISDIR(st.st_mode)) remove_tree(child);
            else assert(unlink(child) == 0);
        }
        assert(closedir(directory) == 0);
        assert(rmdir(path) == 0);
    } else {
        assert(unlink(path) == 0);
    }
}

static void create_mmc(const char *sys_class, const char *name,
                       const char *type, const char *removable,
                       const char *cid, const char *card_name)
{
    char block[512];
    char device[512];
    char path[512];
    join_path(block, sizeof(block), sys_class, name);
    join_path(device, sizeof(device), block, "device");
    make_directory(block);
    make_directory(device);
    join_path(path, sizeof(path), device, "type");
    write_text(path, type);
    join_path(path, sizeof(path), block, "removable");
    write_text(path, removable);
    join_path(path, sizeof(path), device, "cid");
    write_text(path, cid);
    join_path(path, sizeof(path), device, "name");
    write_text(path, card_name);
    join_path(path, sizeof(path), block, "size");
    write_text(path, "62333952\n");
}

static void set_mmc_identity(const char *sys_class, const char *name,
                             const char *type, const char *removable)
{
    char block[512];
    char device[512];
    char path[512];
    join_path(block, sizeof(block), sys_class, name);
    join_path(device, sizeof(device), block, "device");
    join_path(path, sizeof(path), device, "type");
    write_text_atomic(path, type);
    join_path(path, sizeof(path), block, "removable");
    write_text_atomic(path, removable);
}

static void create_partition(const char *sys_class, const char *name,
                             const char *partlabel, const char *partuuid)
{
    char partition[512];
    char path[512];
    char uevent[512];
    join_path(partition, sizeof(partition), sys_class, name);
    make_directory(partition);
    join_path(path, sizeof(path), partition, "partition");
    write_text(path, "1\n");
    join_path(path, sizeof(path), partition, "uevent");
    snprintf(uevent, sizeof(uevent),
             "DEVNAME=%s\nPARTNAME=%s\nPARTUUID=%s\n",
             name, partlabel, partuuid);
    write_text(path, uevent);
}

static void set_partlabel(const char *sys_class, const char *name,
                          const char *partlabel)
{
    char partition[512];
    char path[512];
    char uevent[512];
    join_path(partition, sizeof(partition), sys_class, name);
    join_path(path, sizeof(path), partition, "uevent");
    snprintf(uevent, sizeof(uevent),
             "DEVNAME=%s\nPARTNAME=%s\nPARTUUID=test-uuid\n",
             name, partlabel);
    write_text_atomic(path, uevent);
}

typedef struct concurrent_test_context {
    const char *mountinfo;
    const char *sys_class;
    const char *expected;
    atomic_int failed;
} concurrent_test_context_t;

static void *resolve_repeatedly(void *opaque)
{
    concurrent_test_context_t *context = opaque;
    for (int i = 0; i < 10; i++) {
        char directory[RECORDING_STORAGE_PATH_MAX];
        int result = recording_storage_resolve_with_paths(
            "sdcard", context->mountinfo, context->sys_class,
            directory, sizeof(directory));
        if (result == 0 && strcmp(directory, context->expected) != 0) {
            atomic_store(&context->failed, 1);
        }
    }
    return NULL;
}

int main(void)
{
    char temporary[] = "/tmp/recording-storage-XXXXXX";
    char mountinfo[512];
    char sys_class[512];
    char sd_mount[512];
    char other_mount[512];
    char expected[RECORDING_STORAGE_PATH_MAX];
    char directory[RECORDING_STORAGE_PATH_MAX];
    char contents[4096];
    char policy_file[512];
    char partition_path[512];
    storage_device_info_t info;
    recording_storage_guard_t guard = RECORDING_STORAGE_GUARD_INITIALIZER;
    recording_storage_policy_config_t saved_policy = {1, 268435456ULL};
    recording_storage_policy_config_t loaded_policy = {0};
    static const char *const protected_labels[] = {
        "misc", "boot", "system_a", "system_b", "recovery", "userdata",
    };

    assert(mkdtemp(temporary) != NULL);
    join_path(mountinfo, sizeof(mountinfo), temporary, "mountinfo");
    join_path(policy_file, sizeof(policy_file), temporary, "storage.conf");
    join_path(sys_class, sizeof(sys_class), temporary, "sys-class-block");
    join_path(sd_mount, sizeof(sd_mount), temporary, "sdcard0");
    join_path(other_mount, sizeof(other_mount), temporary, "other");
    make_directory(sys_class);
    make_directory(sd_mount);
    make_directory(other_mount);
    create_mmc(sys_class, "mmcblk0", "MMC\n", "0\n", "emmc-cid\n",
               "internal-emmc\n");
    create_partition(sys_class, "mmcblk0p1", "rootfs", "emmc-root");
    create_mmc(sys_class, "mmcblk1", "SD\n", "1\n", "sd-cid\n",
               "external-sd\n");
    create_partition(sys_class, "mmcblk1p1", "recordings", "sd-data");
    join_path(expected, sizeof(expected), sd_mount, "recordings");

    snprintf(contents, sizeof(contents),
             "20 1 179:1 / / rw,relatime - ext4 /dev/mmcblk0p1 rw\n"
             "21 1 179:9 / %s rw,relatime - vfat /dev/mmcblk1p1 rw\n",
             sd_mount);
    write_text(mountinfo, contents);

    /* 正常编号：只有 type=SD 的 mmcblk1 可被选择。 */
    assert(recording_storage_resolve_with_paths(
               "sdcard", mountinfo, sys_class,
               directory, sizeof(directory)) == 0);
    assert(strcmp(directory, expected) == 0);
    assert(recording_storage_resolve_with_paths(
               "auto", mountinfo, sys_class,
               directory, sizeof(directory)) == 0);
    assert(strcmp(directory, expected) == 0);
    assert(storage_detect_external_sd_with_paths(
               &info, mountinfo, sys_class) == 1);
    assert(strcmp(info.block_device, "/dev/mmcblk1") == 0);
    assert(strcmp(info.partition_device, "/dev/mmcblk1p1") == 0);
    assert(info.mounted && info.writable && info.is_external_sd);
    assert(storage_validate_external_sd_with_paths(&info, sys_class) == 0);
    assert(storage_verify_mount_target_with_paths(
               &info, mountinfo, sys_class) == 0);
    assert(storage_is_safe_record_path_with_paths(
               expected, mountinfo, sys_class));
    assert(recording_storage_validate_directory_with_paths(
               expected, mountinfo, sys_class) == 0);
    assert(recording_storage_guard_validate_with_paths(
               &guard, expected, mountinfo, sys_class) == 0);

    /* 同一挂载路径的分区源或 CID 改变时，本次录像会话必须停止。 */
    create_partition(sys_class, "mmcblk1p2", "recordings2", "sd-data-2");
    snprintf(contents, sizeof(contents),
             "20 1 179:1 / / rw,relatime - ext4 /dev/mmcblk0p1 rw\n"
             "21 1 179:10 / %s rw,relatime - vfat /dev/mmcblk1p2 rw\n",
             sd_mount);
    write_text(mountinfo, contents);
    assert(recording_storage_guard_validate_with_paths(
               &guard, expected, mountinfo, sys_class) ==
           RECORDING_STORAGE_UNAVAILABLE);
    join_path(partition_path, sizeof(partition_path), sys_class, "mmcblk1p2");
    remove_tree(partition_path);
    snprintf(contents, sizeof(contents),
             "20 1 179:1 / / rw,relatime - ext4 /dev/mmcblk0p1 rw\n"
             "21 1 179:9 / %s rw,relatime - vfat /dev/mmcblk1p1 rw\n",
             sd_mount);
    write_text(mountinfo, contents);
    recording_storage_guard_reset(&guard);
    assert(recording_storage_guard_validate_with_paths(
               &guard, expected, mountinfo, sys_class) == 0);
    {
        char block[512];
        char device[512];
        char cid_path[512];
        join_path(block, sizeof(block), sys_class, "mmcblk1");
        join_path(device, sizeof(device), block, "device");
        join_path(cid_path, sizeof(cid_path), device, "cid");
        write_text_atomic(cid_path, "replacement-cid\n");
        assert(recording_storage_guard_validate_with_paths(
                   &guard, expected, mountinfo, sys_class) ==
               RECORDING_STORAGE_UNAVAILABLE);
        write_text_atomic(cid_path, "sd-cid\n");
        recording_storage_guard_reset(&guard);
    }

    /* 只有 eMMC 时，挂载点即使叫 sdcard0 也绝不作为兼容兜底。 */
    set_mmc_identity(sys_class, "mmcblk1", "MMC\n", "0\n");
    assert(recording_storage_resolve_with_paths(
               "sdcard", mountinfo, sys_class,
               directory, sizeof(directory)) == RECORDING_STORAGE_UNAVAILABLE);
    assert(recording_storage_resolve_with_paths(
               "auto", mountinfo, sys_class,
               directory, sizeof(directory)) == RECORDING_STORAGE_UNAVAILABLE);
    assert(storage_detect_external_sd_with_paths(
               &info, mountinfo, sys_class) == 0);

    /* Rockchip MMC 内核会让可热插拔 SD 报 removable=0，仍按 type=SD 识别。 */
    set_mmc_identity(sys_class, "mmcblk1", "SD\n", "0\n");
    assert(recording_storage_resolve_with_paths(
               "sdcard", mountinfo, sys_class,
               directory, sizeof(directory)) == 0);
    assert(strcmp(directory, expected) == 0);
    assert(storage_detect_external_sd_with_paths(
               &info, mountinfo, sys_class) == 1);
    assert(info.is_external_sd && !info.removable);

    /* removable 节点只是诊断信息；节点缺失也不能否定 type=SD。 */
    {
        char block[512];
        char removable_path[512];
        join_path(block, sizeof(block), sys_class, "mmcblk1");
        join_path(removable_path, sizeof(removable_path), block, "removable");
        assert(unlink(removable_path) == 0);
        assert(recording_storage_resolve_with_paths(
                   "sdcard", mountinfo, sys_class,
                   directory, sizeof(directory)) == 0);
        write_text(removable_path, "0\n");
    }

    /* 编号反转：外置 SD 为 mmcblk0 时仍按 sysfs 身份识别。 */
    set_mmc_identity(sys_class, "mmcblk0", "SD\n", "1\n");
    set_mmc_identity(sys_class, "mmcblk1", "MMC\n", "0\n");
    snprintf(contents, sizeof(contents),
             "20 1 179:9 / / rw,relatime - ext4 /dev/mmcblk1p1 rw\n"
             "21 1 179:1 / %s rw,relatime - vfat /dev/mmcblk0p1 rw\n",
             sd_mount);
    write_text(mountinfo, contents);
    assert(recording_storage_resolve_with_paths(
               "sdcard", mountinfo, sys_class,
               directory, sizeof(directory)) == 0);
    assert(strcmp(directory, expected) == 0);
    assert(storage_detect_external_sd_with_paths(
               &info, mountinfo, sys_class) == 1);
    assert(strcmp(info.block_device, "/dev/mmcblk0") == 0);

    /* 恢复常见编号，后续故障注入均不得回退到 mmcblk0。 */
    set_mmc_identity(sys_class, "mmcblk0", "MMC\n", "0\n");
    set_mmc_identity(sys_class, "mmcblk1", "SD\n", "1\n");
    snprintf(contents, sizeof(contents),
             "20 1 179:1 / / rw,relatime - ext4 /dev/mmcblk0p1 rw\n"
             "21 1 179:9 / %s rw,relatime - vfat /dev/mmcblk1p1 rw\n",
             sd_mount);
    write_text(mountinfo, contents);

    /* SD 存在但没有分区：只报告卡存在，不选裸盘、不格式化。 */
    join_path(partition_path, sizeof(partition_path), sys_class, "mmcblk1p1");
    remove_tree(partition_path);
    snprintf(contents, sizeof(contents),
             "20 1 179:1 / / rw,relatime - ext4 /dev/mmcblk0p1 rw\n"
             "21 1 179:9 / %s rw,relatime - vfat /dev/mmcblk1p1 rw\n",
             sd_mount);
    write_text(mountinfo, contents);
    assert(storage_detect_external_sd_with_paths(
               &info, mountinfo, sys_class) == 1);
    assert(info.partition_device[0] == '\0');
    assert(recording_storage_resolve_with_paths(
               "sdcard", mountinfo, sys_class,
               directory, sizeof(directory)) == RECORDING_STORAGE_UNAVAILABLE);
    assert(recording_storage_validate_directory_with_paths(
               expected, mountinfo, sys_class) == RECORDING_STORAGE_UNAVAILABLE);
    create_partition(sys_class, "mmcblk1p1", "recordings", "sd-data");

    /* 挂载点被非 SD 文件系统占用时拒绝，防止写入其下普通目录。 */
    snprintf(contents, sizeof(contents),
             "20 1 179:1 / / rw,relatime - ext4 /dev/mmcblk0p1 rw\n"
             "22 1 8:1 / %s rw,relatime - ext4 /dev/sda1 rw\n",
             sd_mount);
    write_text(mountinfo, contents);
    assert(!storage_is_safe_record_path_with_paths(
        expected, mountinfo, sys_class));
    assert(recording_storage_validate_directory_with_paths(
               expected, mountinfo, sys_class) == RECORDING_STORAGE_UNAVAILABLE);

    /* 系统分区标签保护列表：即使位于外置 SD 也拒绝普通业务。 */
    for (size_t i = 0; i < sizeof(protected_labels) /
                            sizeof(protected_labels[0]); i++) {
        set_partlabel(sys_class, "mmcblk1p1", protected_labels[i]);
        snprintf(contents, sizeof(contents),
                 "20 1 179:1 / / rw,relatime - ext4 /dev/mmcblk0p1 rw\n"
                 "21 1 179:9 / %s rw,relatime - vfat /dev/mmcblk1p1 rw\n",
                 sd_mount);
        write_text(mountinfo, contents);
        assert(recording_storage_resolve_with_paths(
                   "sdcard", mountinfo, sys_class,
                   directory, sizeof(directory)) ==
               RECORDING_STORAGE_UNAVAILABLE);
    }
    set_partlabel(sys_class, "mmcblk1p1", "recordings");

    /* 枚举/录像校验期间节点消失：报不可用，不改选 eMMC。 */
    {
        char block[512];
        char device[512];
        char type_path[512];
        join_path(block, sizeof(block), sys_class, "mmcblk1");
        join_path(device, sizeof(device), block, "device");
        join_path(type_path, sizeof(type_path), device, "type");
        assert(unlink(type_path) == 0);
        assert(recording_storage_resolve_with_paths(
                   "sdcard", mountinfo, sys_class,
                   directory, sizeof(directory)) ==
               RECORDING_STORAGE_UNAVAILABLE);
        write_text(type_path, "SD\n");
    }

    /* 多个 SD 或多个已挂载分区是歧义，不允许“取第一个”。 */
    create_mmc(sys_class, "mmcblk2", "SD\n", "1\n", "sd2-cid\n",
               "external-sd-2\n");
    assert(storage_detect_external_sd_with_paths(
               &info, mountinfo, sys_class) < 0);
    join_path(partition_path, sizeof(partition_path), sys_class, "mmcblk2");
    remove_tree(partition_path);
    create_partition(sys_class, "mmcblk1p2", "data2", "sd-data-2");
    snprintf(contents, sizeof(contents),
             "20 1 179:1 / / rw,relatime - ext4 /dev/mmcblk0p1 rw\n"
             "21 1 179:9 / %s rw,relatime - vfat /dev/mmcblk1p1 rw\n"
             "22 1 179:10 / %s rw,relatime - vfat /dev/mmcblk1p2 rw\n",
             sd_mount, other_mount);
    write_text(mountinfo, contents);
    assert(recording_storage_resolve_with_paths(
               "sdcard", mountinfo, sys_class,
               directory, sizeof(directory)) < 0);

    /* 显式 userdata/local 仍保留；auto 永远不隐式回退到它们。 */
    snprintf(contents, sizeof(contents),
             "20 1 179:1 / / rw,relatime - ext4 /dev/mmcblk0p1 rw\n"
             "23 1 253:0 / /userdata rw,relatime - ext4 /dev/dm-0 rw\n");
    write_text(mountinfo, contents);
    assert(recording_storage_resolve_with_paths(
               "auto", mountinfo, sys_class,
               directory, sizeof(directory)) == RECORDING_STORAGE_UNAVAILABLE);
    assert(recording_storage_resolve_with_paths(
               "local", mountinfo, sys_class,
               directory, sizeof(directory)) == 0);
    assert(strcmp(directory, "./recordings") == 0);

    /* 并发插拔读取：成功结果只能是已验证 SD，永不产生其他路径。 */
    join_path(partition_path, sizeof(partition_path), sys_class, "mmcblk1p2");
    remove_tree(partition_path);
    snprintf(contents, sizeof(contents),
             "20 1 179:1 / / rw,relatime - ext4 /dev/mmcblk0p1 rw\n"
             "21 1 179:9 / %s rw,relatime - vfat /dev/mmcblk1p1 rw\n",
             sd_mount);
    write_text(mountinfo, contents);
    {
        concurrent_test_context_t context = {
            .mountinfo = mountinfo,
            .sys_class = sys_class,
            .expected = expected,
        };
        pthread_t threads[4];
        for (size_t i = 0; i < 4; i++) {
            assert(pthread_create(&threads[i], NULL, resolve_repeatedly,
                                  &context) == 0);
        }
        for (int i = 0; i < 20; i++) {
            set_mmc_identity(sys_class, "mmcblk1",
                             i % 2 ? "SD\n" : "MMC\n",
                             i % 2 ? "1\n" : "0\n");
        }
        set_mmc_identity(sys_class, "mmcblk1", "SD\n", "1\n");
        for (size_t i = 0; i < 4; i++) assert(pthread_join(threads[i], NULL) == 0);
        assert(!atomic_load(&context.failed));
    }

    assert(recording_storage_resolve_with_paths(
               "unknown", mountinfo, sys_class,
               directory, sizeof(directory)) == RECORDING_STORAGE_UNKNOWN);

    assert(recording_storage_policy_load(policy_file, &loaded_policy) == 0);
    assert(recording_storage_policy_save(policy_file, &saved_policy) == 0);
    assert(recording_storage_policy_load(policy_file, &loaded_policy) == 1);
    assert(loaded_policy.full_policy == 1);
    assert(loaded_policy.minimum_free_bytes == 268435456ULL);
    saved_policy.full_policy = 0;
    saved_policy.minimum_free_bytes = 0;
    assert(recording_storage_policy_save(policy_file, &saved_policy) == 0);
    assert(recording_storage_policy_load(policy_file, &loaded_policy) == 1);
    assert(loaded_policy.full_policy == 0);
    assert(loaded_policy.minimum_free_bytes == 0);
    write_text(policy_file, "broken\n");
    assert(recording_storage_policy_load(policy_file, &loaded_policy) < 0);

    remove_tree(temporary);
    puts("recording_storage_test: PASS");
    return 0;
}
