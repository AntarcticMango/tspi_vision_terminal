#ifndef UDP_STREAMER_H
#define UDP_STREAMER_H

#include <stddef.h>
#include <stdint.h>
#include <sys/socket.h>

#include "frame_queue.h"

#define UDP_STREAMER_DEFAULT_DATAGRAM_SIZE 1400

/*
 * udp_streamer_config_t
 * UDP 推流目标配置。
 *
 * max_datagram_size 表示单个 UDP datagram 的最大总大小，包含自定义包头。
 * 设为 <=0 时使用 UDP_STREAMER_DEFAULT_DATAGRAM_SIZE。
 */
typedef struct udp_streamer_config {
    const char *host;
    int port;
    int max_datagram_size;
} udp_streamer_config_t;

/*
 * udp_streamer_t
 * UDP 推流运行时上下文。
 */
typedef struct udp_streamer {
    int fd;
    int max_datagram_size;
    struct sockaddr_storage addr;
    socklen_t addr_len;
    uint8_t *packet_buffer;
    uint32_t next_frame_id;
    unsigned long frames_sent;
    unsigned long packets_sent;
    unsigned long send_errors;
} udp_streamer_t;

int udp_streamer_init(udp_streamer_t *streamer, const udp_streamer_config_t *cfg);
int udp_streamer_send_frame(udp_streamer_t *streamer, const video_frame_t *frame);
void udp_streamer_deinit(udp_streamer_t *streamer);

unsigned long udp_streamer_frames_sent(const udp_streamer_t *streamer);
unsigned long udp_streamer_packets_sent(const udp_streamer_t *streamer);
unsigned long udp_streamer_send_errors(const udp_streamer_t *streamer);

#endif
