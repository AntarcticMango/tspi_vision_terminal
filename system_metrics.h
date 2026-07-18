#ifndef SYSTEM_METRICS_H
#define SYSTEM_METRICS_H

#include <stdint.h>

/* 从 Linux /proc 文件系统取得的轻量系统资源快照。 */
typedef struct system_metrics_snapshot {
    int cpu_valid;
    double cpu_usage_percent;
    int memory_valid;
    uint64_t memory_available_bytes;
    uint64_t memory_total_bytes;
    int network_valid;
    double network_download_bytes_per_second;
    double network_upload_bytes_per_second;
} system_metrics_snapshot_t;

/* 保存上一次 /proc/stat 计数，用相邻采样差值计算 CPU 使用率。 */
typedef struct system_metrics {
    uint64_t previous_cpu_total;
    uint64_t previous_cpu_idle;
    double last_cpu_usage_percent;
    int cpu_baseline_valid;
    int last_cpu_valid;
    uint64_t previous_network_rx_bytes;
    uint64_t previous_network_tx_bytes;
    double previous_network_monotonic;
    double last_network_download_bytes_per_second;
    double last_network_upload_bytes_per_second;
    int network_baseline_valid;
    int last_network_valid;
} system_metrics_t;

void system_metrics_init(system_metrics_t *metrics);

/*
 * 读取 /proc/stat、/proc/meminfo 和 /proc/net/dev。CPU/网络第一轮只建立基线；
 * 之后返回区间使用率和收发速率。三项任意一项成功即返回 0。
 */
int system_metrics_sample(system_metrics_t *metrics,
                          system_metrics_snapshot_t *snapshot);

#endif
