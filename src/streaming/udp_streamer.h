#ifndef UDP_STREAMER_H
#define UDP_STREAMER_H

#include <stddef.h>
#include <stdint.h>
#include <sys/socket.h>

#include "capture/frame_queue.h"

#define UDP_STREAMER_DEFAULT_DATAGRAM_SIZE 1400

/*
 * udp_streamer_config_t
 * UDP 推流目标配置。
 *
 * max_datagram_size 表示单个 UDP datagram 的最大总大小，包含自定义包头。
 * 设为 <=0 时使用 UDP_STREAMER_DEFAULT_DATAGRAM_SIZE。
 */
typedef struct udp_streamer_config {
    /* 目标 IPv4/IPv6 地址字符串，例如 192.168.1.10 或 fe80::1。 */
    const char *host;
    /* 目标 UDP 端口，范围 1-65535。 */
    int port;
    /* 单个 UDP 包总长度；可按链路 MTU 调整，<=0 使用默认值。 */
    int max_datagram_size;
} udp_streamer_config_t;

/*
 * udp_streamer_t
 * UDP 推流运行时上下文。
 */
typedef struct udp_streamer {
    /* UDP socket fd；未初始化或已释放时为 -1。 */
    int fd;
    /* 实际使用的 UDP datagram 最大长度。 */
    int max_datagram_size;
    /* 目标地址，兼容 IPv4/IPv6。 */
    struct sockaddr_storage addr;
    /* 目标地址结构体长度。 */
    socklen_t addr_len;
    /* 复用的发包缓冲区，避免每个分片重复 malloc。 */
    uint8_t *packet_buffer;
    /* 自增帧 ID，接收端可按它重组分片。 */
    uint32_t next_frame_id;
    /* 成功发送完整帧的累计数量。 */
    unsigned long frames_sent;
    /* 成功发送 UDP 分片包的累计数量。 */
    unsigned long packets_sent;
    /* sendto 失败或短发送的累计次数。 */
    unsigned long send_errors;
} udp_streamer_t;

/* 初始化 UDP 推流器；cfg 可调整目标地址、端口和分片大小。 */
int udp_streamer_init(udp_streamer_t *streamer, const udp_streamer_config_t *cfg);

/* 将一帧拆成多个带自定义头的 UDP 包发送。 */
int udp_streamer_send_frame(udp_streamer_t *streamer, const video_frame_t *frame);

/* 关闭 socket 并释放内部发包缓冲区。 */
void udp_streamer_deinit(udp_streamer_t *streamer);

/* 返回成功发送的完整帧数量。 */
unsigned long udp_streamer_frames_sent(const udp_streamer_t *streamer);

/* 返回成功发送的 UDP 分片包数量。 */
unsigned long udp_streamer_packets_sent(const udp_streamer_t *streamer);

/* 返回发送失败统计。 */
unsigned long udp_streamer_send_errors(const udp_streamer_t *streamer);

#endif
