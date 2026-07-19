/*
 * logger.h
 * 编译期日志分级宏，利用 Makefile 中已有的 -DDEBUG 标志实现零开销调试日志。
 *
 * 日志级别（按严重程度降序）：
 *   LOG_ERROR  始终编译，用于导致操作中止或数据丢失的严重错误
 *   LOG_WARN   始终编译，用于非致命但需要关注的情况
 *   LOG_INFO   始终编译，用于低频生命周期事件
 *   LOG_DEBUG  仅在 DEBUG 构建中编译，用于高频热路径调试信息
 *
 * 设计要点：
 *   1. Release 构建 (DEBUG 未定义) 中 LOG_DEBUG(...) 编译为 ((void)0)，
 *      参数列表完全不求值，零指令开销。
 *   2. 级别标签长度对齐（中文环境下 8 半角字符），消息从同一列开始。
 *   3. 保留各模块原有的消息前缀惯例（如 "rtp:", "rtsp:", "mpp_h264_rtsp:" 等）。
 */

#ifndef LOGGER_H
#define LOGGER_H

#include <stdio.h>

#define LOG_ERROR(fmt, ...) fprintf(stderr, "[ERROR] " fmt, ##__VA_ARGS__)
#define LOG_WARN(fmt, ...)  fprintf(stderr, "[WARN]  " fmt, ##__VA_ARGS__)
#define LOG_INFO(fmt, ...)  fprintf(stderr, "[INFO]  " fmt, ##__VA_ARGS__)

#ifdef DEBUG
#define LOG_DEBUG(fmt, ...) fprintf(stderr, "[DEBUG] " fmt, ##__VA_ARGS__)
#else
#define LOG_DEBUG(fmt, ...) ((void)0)
#endif

#endif /* LOGGER_H */
