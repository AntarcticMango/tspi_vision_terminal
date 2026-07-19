/*
 * utils.h
 * 项目内跨模块复用的通用工具函数声明。
 */
#ifndef UTILS_H
#define UTILS_H

#include <stddef.h>
#include <stdint.h>

/* 在 H.264 Annex-B 数据中查找 00 00 01 或 00 00 00 01 起始码。
 * 返回起始码地址，未找到时返回 NULL；start_code_size 输出 3 或 4。 */
const uint8_t *find_start_code(const uint8_t *data, const uint8_t *end,
                               int *start_code_size);

/* 将 V4L2 FourCC 整数转换为可读的 4 字符 C 字符串（如 "NV12"）。
 * out 缓冲区长度至少为 5。 */
void fourcc_to_string(uint32_t fmt, char out[5]);

/* 读取 CLOCK_MONOTONIC 并转换为秒，用于计算运行时长和平均帧率，
 * 不受系统时间校准或 NTP 跳变影响。 */
double monotonic_seconds(void);

/* 检查字符串 value 是否以 suffix 结尾（区分大小写）。 */
int has_suffix(const char *value, const char *suffix);

/* 循环 send 直到 size 字节全部发送完成，处理短写和 EINTR。
 * 成功返回 0，失败返回 -1。 */
int send_all(int fd, const char *data, size_t size);

#endif /* UTILS_H */
