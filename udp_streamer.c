#include "udp_streamer.h"

#include <arpa/inet.h>
#include <errno.h>
#include <limits.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#define UDP_STREAM_MAGIC 0x524b5531u /* "RKU1" */
#define UDP_STREAM_VERSION 1u

/*
 * udp_stream_packet_header_t
 * 每个 UDP 分片前的自定义包头，接收端用 frame_id/fragment_* 重组完整帧。
 */
typedef struct udp_stream_packet_header {
    uint32_t magic;
    uint16_t version;
    uint16_t header_size;
    uint32_t frame_id;
    uint16_t fragment_index;
    uint16_t fragment_count;
    uint32_t payload_size;
    uint32_t frame_size;
    uint16_t width;
    uint16_t height;
    uint32_t pixelformat;
    uint32_t timestamp_sec;
    uint32_t timestamp_usec;
} __attribute__((packed)) udp_stream_packet_header_t;

/*
 * clamp_u16
 * 将宽高等 int 参数压到 uint16_t 范围，避免写入包头时溢出。
 */
static uint16_t clamp_u16(int value)
{
    if (value < 0) {
        return 0;
    }
    if (value > UINT16_MAX) {
        return UINT16_MAX;
    }
    return (uint16_t)value;
}

/*
 * parse_target_addr
 * 解析目标 IP 和端口，支持 IPv4/IPv6，返回可直接用于 sendto 的地址族。
 */
static int parse_target_addr(const char *host,
                             int port,
                             struct sockaddr_storage *addr,
                             socklen_t *addr_len)
{
    if (!host || !addr || !addr_len || port <= 0 || port > 65535) {
        return -1;
    }

    memset(addr, 0, sizeof(*addr));

    struct sockaddr_in *addr4 = (struct sockaddr_in *)addr;
    addr4->sin_family = AF_INET;
    addr4->sin_port = htons((uint16_t)port);
    if (inet_pton(AF_INET, host, &addr4->sin_addr) == 1) {
        *addr_len = sizeof(*addr4);
        return AF_INET;
    }

    struct sockaddr_in6 *addr6 = (struct sockaddr_in6 *)addr;
    memset(addr, 0, sizeof(*addr));
    addr6->sin6_family = AF_INET6;
    addr6->sin6_port = htons((uint16_t)port);
    if (inet_pton(AF_INET6, host, &addr6->sin6_addr) == 1) {
        *addr_len = sizeof(*addr6);
        return AF_INET6;
    }

    return -1;
}

/*
 * udp_streamer_init
 * 初始化 UDP socket、目标地址和复用发包缓冲区。
 *
 * max_datagram_size 可按网络 MTU 调整，默认 1400 通常适合普通以太网。
 */
int udp_streamer_init(udp_streamer_t *streamer, const udp_streamer_config_t *cfg)
{
    if (!streamer || !cfg) {
        return -1;
    }

    memset(streamer, 0, sizeof(*streamer));
    streamer->fd = -1;

    int max_datagram_size = cfg->max_datagram_size > 0
                                ? cfg->max_datagram_size
                                : UDP_STREAMER_DEFAULT_DATAGRAM_SIZE;

    if (max_datagram_size <= (int)sizeof(udp_stream_packet_header_t)) {
        fprintf(stderr, "udp_streamer: max_datagram_size too small: %d\n", max_datagram_size);
        return -1;
    }

    int family = parse_target_addr(cfg->host, cfg->port, &streamer->addr, &streamer->addr_len);
    if (family < 0) {
        fprintf(stderr, "udp_streamer: invalid target %s:%d\n",
                cfg->host ? cfg->host : "(null)", cfg->port);
        return -1;
    }

    streamer->fd = socket(family, SOCK_DGRAM, 0);
    if (streamer->fd < 0) {
        perror("udp_streamer socket");
        return -1;
    }

    streamer->packet_buffer = malloc((size_t)max_datagram_size);
    if (!streamer->packet_buffer) {
        perror("udp_streamer malloc packet_buffer");
        close(streamer->fd);
        streamer->fd = -1;
        return -1;
    }

    int sndbuf = 4 * 1024 * 1024;
    if (setsockopt(streamer->fd, SOL_SOCKET, SO_SNDBUF, &sndbuf, sizeof(sndbuf)) < 0) {
        perror("warning: udp_streamer SO_SNDBUF");
    }

    streamer->max_datagram_size = max_datagram_size;
    fprintf(stderr,
            "udp_streamer: target=%s:%d, max_datagram=%d, header=%zu\n",
            cfg->host,
            cfg->port,
            streamer->max_datagram_size,
            sizeof(udp_stream_packet_header_t));

    return 0;
}

/*
 * udp_streamer_send_frame
 * 将一帧原始数据按 payload_capacity 分片，每片带包头后通过 UDP 发出。
 */
int udp_streamer_send_frame(udp_streamer_t *streamer, const video_frame_t *frame)
{
    if (!streamer || streamer->fd < 0 || !streamer->packet_buffer ||
        !frame || !frame->data || frame->size == 0) {
        return -1;
    }

    const size_t header_size = sizeof(udp_stream_packet_header_t);
    const size_t payload_capacity = (size_t)streamer->max_datagram_size - header_size;
    const size_t fragment_count = (frame->size + payload_capacity - 1) / payload_capacity;

    if (fragment_count == 0 || fragment_count > UINT16_MAX || frame->size > UINT32_MAX) {
        fprintf(stderr,
                "udp_streamer: frame too large for UDP fragment header, size=%zu fragments=%zu\n",
                frame->size,
                fragment_count);
        streamer->send_errors++;
        return -1;
    }

    uint32_t frame_id = streamer->next_frame_id++;
    int ret = 0;
    uint8_t *packet = streamer->packet_buffer;

    for (size_t i = 0; i < fragment_count; i++) {
        size_t offset = i * payload_capacity;
        size_t payload_size = frame->size - offset;
        if (payload_size > payload_capacity) {
            payload_size = payload_capacity;
        }

        udp_stream_packet_header_t hdr;
        hdr.magic = htonl(UDP_STREAM_MAGIC);
        hdr.version = htons(UDP_STREAM_VERSION);
        hdr.header_size = htons((uint16_t)header_size);
        hdr.frame_id = htonl(frame_id);
        hdr.fragment_index = htons((uint16_t)i);
        hdr.fragment_count = htons((uint16_t)fragment_count);
        hdr.payload_size = htonl((uint32_t)payload_size);
        hdr.frame_size = htonl((uint32_t)frame->size);
        hdr.width = htons(clamp_u16(frame->width));
        hdr.height = htons(clamp_u16(frame->height));
        hdr.pixelformat = htonl(frame->pixelformat);
        hdr.timestamp_sec = htonl((uint32_t)frame->timestamp.tv_sec);
        hdr.timestamp_usec = htonl((uint32_t)frame->timestamp.tv_usec);

        memcpy(packet, &hdr, header_size);
        memcpy(packet + header_size, frame->data + offset, payload_size);

        ssize_t sent = sendto(streamer->fd,
                              packet,
                              header_size + payload_size,
                              0,
                              (const struct sockaddr *)&streamer->addr,
                              streamer->addr_len);
        if (sent < 0) {
            perror("udp_streamer sendto");
            streamer->send_errors++;
            ret = -1;
            break;
        }

        if ((size_t)sent != header_size + payload_size) {
            fprintf(stderr, "udp_streamer: short send: %zd/%zu\n",
                    sent, header_size + payload_size);
            streamer->send_errors++;
            ret = -1;
            break;
        }

        streamer->packets_sent++;
    }

    if (ret == 0) {
        streamer->frames_sent++;
    }

    return ret;
}

/*
 * udp_streamer_deinit
 * 关闭 UDP socket 并释放发包缓冲区；可安全处理未完全初始化的对象。
 */
void udp_streamer_deinit(udp_streamer_t *streamer)
{
    if (!streamer) {
        return;
    }

    if (streamer->fd >= 0) {
        close(streamer->fd);
        streamer->fd = -1;
    }

    free(streamer->packet_buffer);
    streamer->packet_buffer = NULL;
}

/*
 * udp_streamer_frames_sent
 * 读取完整帧发送成功计数。
 */
unsigned long udp_streamer_frames_sent(const udp_streamer_t *streamer)
{
    return streamer ? streamer->frames_sent : 0;
}

/*
 * udp_streamer_packets_sent
 * 读取 UDP 分片包发送成功计数。
 */
unsigned long udp_streamer_packets_sent(const udp_streamer_t *streamer)
{
    return streamer ? streamer->packets_sent : 0;
}

/*
 * udp_streamer_send_errors
 * 读取 UDP 发送失败计数，便于主循环打印链路状态。
 */
unsigned long udp_streamer_send_errors(const udp_streamer_t *streamer)
{
    return streamer ? streamer->send_errors : 0;
}
