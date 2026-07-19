#include "common/utils.h"

#include <errno.h>
#include <stdint.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

/* ── find_start_code ────────────────────────────────────── */

const uint8_t *find_start_code(const uint8_t *data, const uint8_t *end,
                               int *start_code_size)
{
    const uint8_t *p = data;

    while (p + 3 <= end) {
        if (p[0] == 0x00 && p[1] == 0x00 && p[2] == 0x01) {
            *start_code_size = 3;
            return p;
        }
        if (p + 4 <= end && p[0] == 0x00 && p[1] == 0x00 &&
            p[2] == 0x00 && p[3] == 0x01) {
            *start_code_size = 4;
            return p;
        }
        p++;
    }

    return NULL;
}

/* ── fourcc_to_string ───────────────────────────────────── */

void fourcc_to_string(uint32_t fmt, char out[5])
{
    out[0] = (char)(fmt & 0xff);
    out[1] = (char)((fmt >> 8) & 0xff);
    out[2] = (char)((fmt >> 16) & 0xff);
    out[3] = (char)((fmt >> 24) & 0xff);
    out[4] = '\0';
}

/* ── monotonic_seconds ──────────────────────────────────── */

double monotonic_seconds(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1000000000.0;
}

/* ── has_suffix ─────────────────────────────────────────── */

int has_suffix(const char *value, const char *suffix)
{
    size_t value_length = strlen(value);
    size_t suffix_length = strlen(suffix);
    return value_length >= suffix_length &&
           strcmp(value + value_length - suffix_length, suffix) == 0;
}

/* ── send_all ───────────────────────────────────────────── */

int send_all(int fd, const char *data, size_t size)
{
    while (size > 0) {
        ssize_t sent = send(fd, data, size, MSG_NOSIGNAL);
        if (sent < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (sent == 0) return -1;
        data += sent;
        size -= (size_t)sent;
    }
    return 0;
}
