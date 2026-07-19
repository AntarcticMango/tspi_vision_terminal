#ifndef RECORDING_STORAGE_H
#define RECORDING_STORAGE_H

#include <stddef.h>

#define RECORDING_STORAGE_PATH_MAX 512
#define RECORDING_STORAGE_UNKNOWN (-2)
#define RECORDING_STORAGE_UNAVAILABLE (-3)

/*
 * 将网页使用的受控目标名解析为录像目录。
 * 支持 auto、sdcard、userdata、local；auto 按上述后三者的顺序选择。
 */
int recording_storage_resolve(const char *target_id,
                              char *directory, size_t directory_size);

/* 开始录像前重新确认受管挂载点仍在线且可写。 */
int recording_storage_validate_directory(const char *directory);

#endif
