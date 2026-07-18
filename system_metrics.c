#include "system_metrics.h"

#include <ctype.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#define NETWORK_SAMPLE_MIN_SECONDS 0.2

static double monotonic_seconds(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0.0;
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1000000000.0;
}

static int read_cpu_times(uint64_t *total, uint64_t *idle)
{
    FILE *file;
    char line[512];
    unsigned long long values[10] = {0};
    int count;

    file = fopen("/proc/stat", "r");
    if (!file) return -1;
    if (!fgets(line, sizeof(line), file)) {
        fclose(file);
        return -1;
    }
    fclose(file);

    count = sscanf(line,
                   "cpu %llu %llu %llu %llu %llu %llu %llu %llu %llu %llu",
                   &values[0], &values[1], &values[2], &values[3], &values[4],
                   &values[5], &values[6], &values[7], &values[8], &values[9]);
    if (count < 4) return -1;

    *total = 0;
    /* guest/guest_nice 已包含在 user/nice 中，不能重复计入 total。 */
    for (int i = 0; i < count && i < 8; i++) {
        *total += (uint64_t)values[i];
    }
    *idle = (uint64_t)values[3];
    if (count > 4) *idle += (uint64_t)values[4];
    return *total > 0 ? 0 : -1;
}

static int read_memory(uint64_t *available_bytes, uint64_t *total_bytes)
{
    FILE *file;
    char line[256];
    unsigned long long total_kb = 0;
    unsigned long long available_kb = 0;
    unsigned long long free_kb = 0;
    unsigned long long buffers_kb = 0;
    unsigned long long cached_kb = 0;
    unsigned long long reclaimable_kb = 0;
    unsigned long long shmem_kb = 0;

    file = fopen("/proc/meminfo", "r");
    if (!file) return -1;
    while (fgets(line, sizeof(line), file)) {
        unsigned long long value;
        if (sscanf(line, "MemTotal: %llu kB", &value) == 1) {
            total_kb = value;
        } else if (sscanf(line, "MemAvailable: %llu kB", &value) == 1) {
            available_kb = value;
        } else if (sscanf(line, "MemFree: %llu kB", &value) == 1) {
            free_kb = value;
        } else if (sscanf(line, "Buffers: %llu kB", &value) == 1) {
            buffers_kb = value;
        } else if (sscanf(line, "Cached: %llu kB", &value) == 1) {
            cached_kb = value;
        } else if (sscanf(line, "SReclaimable: %llu kB", &value) == 1) {
            reclaimable_kb = value;
        } else if (sscanf(line, "Shmem: %llu kB", &value) == 1) {
            shmem_kb = value;
        }
    }
    fclose(file);

    if (total_kb == 0) return -1;
    if (available_kb == 0) {
        available_kb = free_kb + buffers_kb + cached_kb + reclaimable_kb;
        available_kb = available_kb > shmem_kb ? available_kb - shmem_kb : 0;
    }
    if (available_kb > total_kb) available_kb = total_kb;

    *available_bytes = (uint64_t)available_kb * 1024U;
    *total_bytes = (uint64_t)total_kb * 1024U;
    return 0;
}

static int read_network_counters(uint64_t *rx_bytes, uint64_t *tx_bytes)
{
    FILE *file;
    char line[512];
    int parsed_interfaces = 0;

    *rx_bytes = 0;
    *tx_bytes = 0;
    file = fopen("/proc/net/dev", "r");
    if (!file) return -1;

    while (fgets(line, sizeof(line), file)) {
        char interface_name[64];
        char *name;
        char *end;
        unsigned long long values[16] = {0};
        int parsed = sscanf(line,
                            " %63[^:]: %llu %llu %llu %llu %llu %llu %llu %llu"
                            " %llu %llu %llu %llu %llu %llu %llu %llu",
                            interface_name,
                            &values[0], &values[1], &values[2], &values[3],
                            &values[4], &values[5], &values[6], &values[7],
                            &values[8], &values[9], &values[10], &values[11],
                            &values[12], &values[13], &values[14], &values[15]);
        if (parsed != 17) continue;
        parsed_interfaces++;

        name = interface_name;
        while (*name && isspace((unsigned char)*name)) name++;
        end = name + strlen(name);
        while (end > name && isspace((unsigned char)end[-1])) *--end = '\0';
        if (strcmp(name, "lo") == 0) continue;

        *rx_bytes += (uint64_t)values[0];
        *tx_bytes += (uint64_t)values[8];
    }
    fclose(file);
    /* 只有 lo 的极简环境也属于合法的“外部网络速率为 0”。 */
    return parsed_interfaces > 0 ? 0 : -1;
}

void system_metrics_init(system_metrics_t *metrics)
{
    if (metrics) memset(metrics, 0, sizeof(*metrics));
}

int system_metrics_sample(system_metrics_t *metrics,
                          system_metrics_snapshot_t *snapshot)
{
    uint64_t total = 0;
    uint64_t idle = 0;
    uint64_t network_rx = 0;
    uint64_t network_tx = 0;
    int cpu_read = -1;
    int memory_read;
    int network_read;

    if (!metrics || !snapshot) return -1;
    memset(snapshot, 0, sizeof(*snapshot));

    cpu_read = read_cpu_times(&total, &idle);
    if (cpu_read == 0) {
        if (metrics->cpu_baseline_valid &&
            total >= metrics->previous_cpu_total &&
            idle >= metrics->previous_cpu_idle) {
            uint64_t total_delta = total - metrics->previous_cpu_total;
            uint64_t idle_delta = idle - metrics->previous_cpu_idle;
            if (total_delta > 0) {
                uint64_t busy_delta = total_delta > idle_delta
                                          ? total_delta - idle_delta
                                          : 0;
                double busy = 100.0 * (double)busy_delta /
                              (double)total_delta;
                if (busy < 0.0) busy = 0.0;
                if (busy > 100.0) busy = 100.0;
                metrics->last_cpu_usage_percent = busy;
                metrics->last_cpu_valid = 1;
            }
        } else {
            metrics->last_cpu_valid = 0;
        }
        metrics->previous_cpu_total = total;
        metrics->previous_cpu_idle = idle;
        metrics->cpu_baseline_valid = 1;
    }

    snapshot->cpu_valid = metrics->last_cpu_valid;
    snapshot->cpu_usage_percent = metrics->last_cpu_usage_percent;
    memory_read = read_memory(&snapshot->memory_available_bytes,
                              &snapshot->memory_total_bytes);
    snapshot->memory_valid = memory_read == 0;

    network_read = read_network_counters(&network_rx, &network_tx);
    if (network_read == 0) {
        double now = monotonic_seconds();
        if (metrics->network_baseline_valid &&
            network_rx >= metrics->previous_network_rx_bytes &&
            network_tx >= metrics->previous_network_tx_bytes) {
            double elapsed = now - metrics->previous_network_monotonic;
            if (elapsed >= NETWORK_SAMPLE_MIN_SECONDS) {
                metrics->last_network_download_bytes_per_second =
                    (double)(network_rx - metrics->previous_network_rx_bytes) / elapsed;
                metrics->last_network_upload_bytes_per_second =
                    (double)(network_tx - metrics->previous_network_tx_bytes) / elapsed;
                metrics->previous_network_rx_bytes = network_rx;
                metrics->previous_network_tx_bytes = network_tx;
                metrics->previous_network_monotonic = now;
                metrics->last_network_valid = 1;
            }
        } else {
            metrics->previous_network_rx_bytes = network_rx;
            metrics->previous_network_tx_bytes = network_tx;
            metrics->previous_network_monotonic = now;
            metrics->network_baseline_valid = 1;
            metrics->last_network_valid = 0;
        }
    }
    snapshot->network_valid = network_read == 0 && metrics->last_network_valid;
    snapshot->network_download_bytes_per_second =
        metrics->last_network_download_bytes_per_second;
    snapshot->network_upload_bytes_per_second =
        metrics->last_network_upload_bytes_per_second;

    return cpu_read == 0 || memory_read == 0 || network_read == 0 ? 0 : -1;
}
