#include "recording/recording_storage.h"

#include <assert.h>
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

static void join_path(char *output, size_t output_size,
                      const char *directory, const char *name)
{
    int length = snprintf(output, output_size, "%s/%s", directory, name);
    assert(length >= 0 && (size_t)length < output_size);
}

int main(void)
{
    char temporary[] = "/tmp/recording-storage-XXXXXX";
    char mountinfo[512];
    char sys_class[512];
    char removable_mmc[512];
    char emmc[512];
    char removable_file[512];
    char emmc_file[512];
    char sd_mount[512];
    char expected[RECORDING_STORAGE_PATH_MAX];
    char directory[RECORDING_STORAGE_PATH_MAX];
    char contents[2048];

    assert(mkdtemp(temporary) != NULL);
    join_path(mountinfo, sizeof(mountinfo), temporary, "mountinfo");
    join_path(sys_class, sizeof(sys_class), temporary, "sys-class-block");
    join_path(removable_mmc, sizeof(removable_mmc), sys_class, "mmcblk1");
    join_path(emmc, sizeof(emmc), sys_class, "mmcblk0");
    join_path(removable_file, sizeof(removable_file), removable_mmc,
              "removable");
    join_path(emmc_file, sizeof(emmc_file), emmc, "removable");
    join_path(sd_mount, sizeof(sd_mount), temporary, "sdcard0");
    assert(mkdir(sys_class, 0700) == 0);
    assert(mkdir(removable_mmc, 0700) == 0);
    assert(mkdir(emmc, 0700) == 0);
    assert(mkdir(sd_mount, 0700) == 0);
    write_text(removable_file, "1\n");
    write_text(emmc_file, "0\n");

    /* mmcblk0 is writable but non-removable; mmcblk1 is the external card. */
    snprintf(contents, sizeof(contents),
             "20 1 179:1 / %s rw,relatime - ext4 /dev/mmcblk0p1 rw\n"
             "21 1 179:9 / %s rw,relatime - vfat /dev/mmcblk1p1 rw\n",
             temporary, sd_mount);
    write_text(mountinfo, contents);

    assert(recording_storage_resolve_with_paths(
               "sdcard", mountinfo, sys_class,
               directory, sizeof(directory)) == 0);
    join_path(expected, sizeof(expected), sd_mount, "recordings");
    assert(strcmp(directory, expected) == 0);
    assert(recording_storage_resolve_with_paths(
               "auto", mountinfo, sys_class,
               directory, sizeof(directory)) == 0);
    assert(strcmp(directory, expected) == 0);

    /* RK356X may expose a real external SD slot with removable=0. */
    write_text(removable_file, "0\n");
    assert(recording_storage_resolve_with_paths(
               "sdcard", mountinfo, sys_class,
               directory, sizeof(directory)) == 0);
    assert(strcmp(directory, expected) == 0);

    /* A non-removable mmc mount without an SD-card mount name stays excluded. */
    snprintf(contents, sizeof(contents),
             "21 1 179:9 / %s rw,relatime - vfat /dev/mmcblk1p1 rw\n",
             temporary);
    write_text(mountinfo, contents);
    assert(recording_storage_resolve_with_paths(
               "sdcard", mountinfo, sys_class,
               directory, sizeof(directory)) == RECORDING_STORAGE_UNAVAILABLE);

    /* A read-only card is not selected; auto safely falls back to local. */
    snprintf(contents, sizeof(contents),
             "21 1 179:9 / %s ro,relatime - vfat /dev/mmcblk1p1 ro\n",
             sd_mount);
    write_text(mountinfo, contents);
    assert(recording_storage_resolve_with_paths(
               "sdcard", mountinfo, sys_class,
               directory, sizeof(directory)) == RECORDING_STORAGE_UNAVAILABLE);
    assert(recording_storage_resolve_with_paths(
               "auto", mountinfo, sys_class,
               directory, sizeof(directory)) == 0);
    assert(strcmp(directory, "./recordings") == 0);

    assert(recording_storage_resolve_with_paths(
               "unknown", mountinfo, sys_class,
               directory, sizeof(directory)) == RECORDING_STORAGE_UNKNOWN);
    assert(recording_storage_resolve("local", directory,
                                     sizeof(directory)) == 0);
    assert(strcmp(directory, "./recordings") == 0);
    assert(recording_storage_validate_directory(directory) == 0);

    assert(unlink(removable_file) == 0);
    assert(unlink(emmc_file) == 0);
    assert(unlink(mountinfo) == 0);
    assert(rmdir(sd_mount) == 0);
    assert(rmdir(removable_mmc) == 0);
    assert(rmdir(emmc) == 0);
    assert(rmdir(sys_class) == 0);
    assert(rmdir(temporary) == 0);
    puts("recording_storage_test: PASS");
    return 0;
}
