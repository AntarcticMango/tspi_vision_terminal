#include "system_metrics.h"

#include <assert.h>
#include <stdio.h>
#include <time.h>

int main(void)
{
    system_metrics_t metrics;
    system_metrics_snapshot_t snapshot;
    const struct timespec interval = {.tv_sec = 0, .tv_nsec = 50000000};

    system_metrics_init(&metrics);
    assert(system_metrics_sample(&metrics, &snapshot) == 0);
    assert(snapshot.memory_valid);
    assert(snapshot.memory_total_bytes > 0);
    assert(snapshot.memory_available_bytes <= snapshot.memory_total_bytes);

    for (int i = 0; i < 40 && (!snapshot.cpu_valid || !snapshot.network_valid); i++) {
        nanosleep(&interval, NULL);
        assert(system_metrics_sample(&metrics, &snapshot) == 0);
    }
    assert(snapshot.cpu_valid);
    assert(snapshot.cpu_usage_percent >= 0.0);
    assert(snapshot.cpu_usage_percent <= 100.0);
    assert(snapshot.memory_valid);
    assert(snapshot.network_valid);
    assert(snapshot.network_download_bytes_per_second >= 0.0);
    assert(snapshot.network_upload_bytes_per_second >= 0.0);
    puts("system_metrics_test: PASS");
    return 0;
}
