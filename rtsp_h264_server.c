#include "rtsp_h264_server.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

#define RTSP_RECV_BUFFER_SIZE 4096
#define RTSP_RESPONSE_SIZE 4096
#define RTP_H264_PAYLOAD_TYPE 96
#define RTP_HEADER_SIZE 12
#define RTP_MAX_PAYLOAD_SIZE 1200
#define RTP_MAX_PACKET_SIZE (RTP_HEADER_SIZE + RTP_MAX_PAYLOAD_SIZE)
#define H264_PACKET_QUEUE_CAPACITY 8

static const char g_base64_table[] =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

struct rtsp_h264_packet {
    uint8_t *data;
    size_t size;
    struct rtsp_h264_packet *next;
};

static double monotonic_seconds(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1000000000.0;
}

/*
 * free_h264_packet
 * 释放一个已深拷贝入队的 H.264 packet 节点。
 *
 * 参数:
 *   packet 要释放的 packet。传入 NULL 时函数直接返回。
 *
 * 返回值:
 *   无。
 */
static void free_h264_packet(rtsp_h264_packet_t *packet)
{
    if (!packet) {
        return;
    }

    free(packet->data);
    free(packet);
}

/*
 * pop_h264_packet_locked
 * 从 H.264 packet 队列头部弹出一个节点。
 *
 * 参数:
 *   server RTSP 服务上下文。调用者必须已经持有 server->mutex。
 *
 * 返回值:
 *   成功时返回弹出的 packet；队列为空时返回 NULL。
 */
static rtsp_h264_packet_t *pop_h264_packet_locked(rtsp_h264_server_t *server)
{
    rtsp_h264_packet_t *packet = server->packet_head;

    if (!packet) {
        return NULL;
    }

    server->packet_head = packet->next;
    if (!server->packet_head) {
        server->packet_tail = NULL;
    }
    packet->next = NULL;
    server->packet_count--;
    return packet;
}

/*
 * clear_h264_packet_queue_locked
 * 清空 H.264 packet 队列并释放所有尚未发送的 packet。
 *
 * 参数:
 *   server RTSP 服务上下文。调用者必须已经持有 server->mutex。
 *
 * 返回值:
 *   无。
 */
static void clear_h264_packet_queue_locked(rtsp_h264_server_t *server)
{
    rtsp_h264_packet_t *packet = server->packet_head;

    server->packet_head = NULL;
    server->packet_tail = NULL;
    server->packet_count = 0;

    while (packet) {
        rtsp_h264_packet_t *next = packet->next;
        free_h264_packet(packet);
        packet = next;
    }
}

static void *rtp_sender_thread(void *arg);

/*
 * set_reuseaddr
 * 允许 RTSP 监听端口在进程重启后快速复用。
 *
 * 参数:
 *   fd 已创建的 socket fd。
 *
 * 返回值:
 *   setsockopt 的返回值；0 表示成功，-1 表示失败。
 */
static int set_reuseaddr(int fd)
{
    int yes = 1;
    return setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
}

/*
 * make_tcp_server_socket
 * 创建 RTSP TCP 监听 socket，绑定 0.0.0.0 并允许多个客户端排队连接。
 *
 * 参数:
 *   port RTSP TCP 监听端口。
 *
 * 返回值:
 *   成功时返回监听 socket fd。
 *  -1  表示 socket 创建、bind 或 listen 失败。
 */
static int make_tcp_server_socket(int port)
{
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        perror("rtsp socket");
        return -1;
    }

    set_reuseaddr(fd);

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons((uint16_t)port);

    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        perror("rtsp bind");
        close(fd);
        return -1;
    }

    if (listen(fd, RTSP_H264_MAX_CLIENTS) < 0) {
        perror("rtsp listen");
        close(fd);
        return -1;
    }

    return fd;
}

/*
 * make_udp_socket
 * 创建 RTP/RTCP UDP socket，由系统分配本地端口并返回给 SETUP 响应。
 *
 * 参数:
 *   out_port 输出参数，成功时保存系统分配的本地 UDP 端口；可为 NULL。
 *
 * 返回值:
 *   成功时返回 UDP socket fd。
 *  -1  表示 socket 创建、bind 或 getsockname 失败。
 */
static int make_udp_socket(uint16_t *out_port)
{
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) {
        perror("rtp socket");
        return -1;
    }

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = 0;

    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        perror("rtp bind");
        close(fd);
        return -1;
    }

    socklen_t addr_len = sizeof(addr);
    if (getsockname(fd, (struct sockaddr *)&addr, &addr_len) < 0) {
        perror("rtp getsockname");
        close(fd);
        return -1;
    }

    if (out_port) {
        *out_port = ntohs(addr.sin_port);
    }

    return fd;
}

/*
 * base64_encode
 * 将 SPS/PPS 编成 SDP fmtp 字段需要的 base64 字符串。
 *
 * 参数:
 *   src      输入二进制数据。
 *   src_len  输入数据字节数。
 *   dst      输出字符串缓冲区。
 *   dst_size 输出缓冲区大小。
 *
 * 返回值:
 *   写入 dst 的 base64 字符数量，不包含结尾 '\0'。
 */
static size_t base64_encode(const uint8_t *src, size_t src_len, char *dst, size_t dst_size)
{
    size_t out = 0;

    for (size_t i = 0; i < src_len; i += 3) {
        uint32_t v = (uint32_t)src[i] << 16;
        int remain = (int)(src_len - i);

        if (remain > 1) {
            v |= (uint32_t)src[i + 1] << 8;
        }
        if (remain > 2) {
            v |= src[i + 2];
        }

        if (out + 4 >= dst_size) {
            break;
        }

        dst[out++] = g_base64_table[(v >> 18) & 0x3f];
        dst[out++] = g_base64_table[(v >> 12) & 0x3f];
        dst[out++] = remain > 1 ? g_base64_table[(v >> 6) & 0x3f] : '=';
        dst[out++] = remain > 2 ? g_base64_table[v & 0x3f] : '=';
    }

    if (dst_size > 0) {
        dst[out < dst_size ? out : dst_size - 1] = '\0';
    }

    return out;
}

/*
 * sockaddr_to_ip_string
 * 将 socket 地址中的 IPv4 地址转换为字符串。
 *
 * 参数:
 *   addr    输入 socket 地址。
 *   ip      输出字符串缓冲区。
 *   ip_size 输出缓冲区大小。
 *
 * 返回值:
 *   无。转换失败时输出默认值 "0.0.0.0"。
 */
static void sockaddr_to_ip_string(const struct sockaddr *addr, char *ip, size_t ip_size)
{
    if (!ip || ip_size == 0) {
        return;
    }

    snprintf(ip, ip_size, "0.0.0.0");

    if (!addr) {
        return;
    }

    if (addr->sa_family == AF_INET) {
        const struct sockaddr_in *in = (const struct sockaddr_in *)addr;
        if (inet_ntop(AF_INET, &in->sin_addr, ip, (socklen_t)ip_size)) {
            return;
        }
    }
}

static uint16_t sockaddr_port(const struct sockaddr *addr)
{
    if (addr && addr->sa_family == AF_INET) {
        return ntohs(((const struct sockaddr_in *)addr)->sin_port);
    }
    return 0;
}

/*
 * get_rtsp_local_ip
 * 获取当前 RTSP TCP 连接在本机侧使用的 IPv4 地址。
 *
 * 参数:
 *   fd      已连接的 RTSP TCP socket。
 *   ip      输出字符串缓冲区。
 *   ip_size 输出缓冲区大小。
 *
 * 返回值:
 *   无。获取失败时输出默认值 "0.0.0.0"。
 */
static void get_rtsp_local_ip(int fd, char *ip, size_t ip_size)
{
    struct sockaddr_storage addr;
    socklen_t addr_len = sizeof(addr);

    if (!ip || ip_size == 0) {
        return;
    }

    snprintf(ip, ip_size, "0.0.0.0");
    memset(&addr, 0, sizeof(addr));

    if (getsockname(fd, (struct sockaddr *)&addr, &addr_len) == 0) {
        sockaddr_to_ip_string((const struct sockaddr *)&addr, ip, ip_size);
    }
}

/*
 * find_start_code
 * 在 Annex-B H.264 数据中查找 00 00 01 或 00 00 00 01 起始码。
 *
 * 参数:
 *   data            搜索起始位置。
 *   end             搜索结束位置，指向数据末尾后一字节。
 *   start_code_size 输出参数，保存找到的起始码长度。
 *
 * 返回值:
 *   找到时返回起始码地址；未找到时返回 NULL。
 */
static const uint8_t *find_start_code(const uint8_t *data, const uint8_t *end, int *start_code_size)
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

/*
 * build_sdp_params
 * 从编码器 extra_data 中提取 SPS/PPS，生成 profile-level-id 和 sprop-parameter-sets。
 *
 * 参数:
 *   server          RTSP 服务上下文，函数会写入 SDP 相关字段。
 *   extra_data      H.264 extra data，通常包含 Annex-B SPS/PPS。
 *   extra_data_size extra_data 字节数。
 *
 * 返回值:
 *   无。
 */
static void build_sdp_params(rtsp_h264_server_t *server,
                             const uint8_t *extra_data,
                             size_t extra_data_size)
{
    strncpy(server->profile_level_id, "42e01f", sizeof(server->profile_level_id) - 1);
    server->profile_level_id[sizeof(server->profile_level_id) - 1] = '\0';
    server->sprop_parameter_sets[0] = '\0';

    if (!extra_data || extra_data_size == 0) {
        return;
    }

    const uint8_t *end = extra_data + extra_data_size;
    const uint8_t *p = extra_data;
    const uint8_t *sps = NULL;
    const uint8_t *pps = NULL;
    size_t sps_len = 0;
    size_t pps_len = 0;

    while (p < end) {
        int start_size = 0;
        const uint8_t *start = find_start_code(p, end, &start_size);
        if (!start) {
            break;
        }

        const uint8_t *nal = start + start_size;
        p = nal;

        int next_start_size = 0;
        const uint8_t *next = find_start_code(p, end, &next_start_size);
        const uint8_t *nal_end = next ? next : end;

        while (nal_end > nal && nal_end[-1] == 0x00) {
            nal_end--;
        }

        if (nal < nal_end) {
            uint8_t nal_type = nal[0] & 0x1f;
            if (nal_type == 7) {
                sps = nal;
                sps_len = (size_t)(nal_end - nal);
                if (sps_len >= 4) {
                    snprintf(server->profile_level_id,
                             sizeof(server->profile_level_id),
                             "%02x%02x%02x",
                             sps[1],
                             sps[2],
                             sps[3]);
                }
            } else if (nal_type == 8) {
                pps = nal;
                pps_len = (size_t)(nal_end - nal);
            }
        }

        p = nal_end;
    }

    if (sps && pps) {
        char sps_b64[128];
        char pps_b64[128];
        base64_encode(sps, sps_len, sps_b64, sizeof(sps_b64));
        base64_encode(pps, pps_len, pps_b64, sizeof(pps_b64));
        snprintf(server->sprop_parameter_sets,
                 sizeof(server->sprop_parameter_sets),
                 "%s,%s",
                 sps_b64,
                 pps_b64);
    }
}

/*
 * find_header_value
 * 在 RTSP 请求中按 header 名查找冒号后的值起始位置。
 *
 * 参数:
 *   request     RTSP 请求字符串。
 *   header_name 要查找的 header 名，不包含冒号。
 *
 * 返回值:
 *   找到时返回 header value 起始位置；未找到时返回 NULL。
 */
static const char *find_header_value(const char *request, const char *header_name)
{
    size_t name_len = strlen(header_name);
    const char *p = request;

    while ((p = strstr(p, header_name)) != NULL) {
        if ((p == request || p[-1] == '\n') && p[name_len] == ':') {
            p += name_len + 1;
            while (*p == ' ' || *p == '\t') {
                p++;
            }
            return p;
        }
        p += name_len;
    }

    return NULL;
}

/*
 * parse_cseq
 * 解析 RTSP CSeq；缺失时返回 1，保证响应仍带序号。
 *
 * 参数:
 *   request RTSP 请求字符串。
 *
 * 返回值:
 *   解析出的 CSeq；缺失或无法解析时返回 1。
 */
static int parse_cseq(const char *request)
{
    const char *p = find_header_value(request, "CSeq");
    return p ? atoi(p) : 1;
}

/*
 * parse_client_ports
 * 从 SETUP 的 Transport 头解析播放器提供的 RTP/RTCP 端口。
 *
 * 参数:
 *   request   RTSP SETUP 请求字符串。
 *   rtp_port  输出参数，保存客户端 RTP 端口。
 *   rtcp_port 输出参数，保存客户端 RTCP 端口。
 *
 * 返回值:
 *   0  表示解析成功。
 *  -1  表示缺少 client_port 或格式不符合预期。
 */
static int parse_client_ports(const char *request, int *rtp_port, int *rtcp_port)
{
    const char *p = strstr(request, "client_port=");
    if (!p) {
        return -1;
    }

    p += strlen("client_port=");
    if (sscanf(p, "%d-%d", rtp_port, rtcp_port) != 2) {
        return -1;
    }

    return 0;
}

/*
 * send_all
 * 循环 send，尽量把 RTSP 响应完整写入 TCP socket。
 *
 * 参数:
 *   fd   已连接的 RTSP TCP socket。
 *   data 要发送的数据地址。
 *   size 要发送的数据字节数。
 *
 * 返回值:
 *   成功时返回实际发送的字节数。
 *  -1  表示 send 失败。
 */
static ssize_t send_all(int fd, const char *data, size_t size)
{
    size_t sent_total = 0;

    while (sent_total < size) {
        ssize_t sent = send(fd, data + sent_total, size - sent_total, MSG_NOSIGNAL);
        if (sent < 0) {
            if (errno == EINTR) {
                continue;
            }
            return -1;
        }
        if (sent == 0) {
            break;
        }
        sent_total += (size_t)sent;
    }

    return (ssize_t)sent_total;
}

/*
 * send_simple_response
 * 发送不带 body 的通用 RTSP 200 OK 响应，可追加 Transport/Public/Session 等头。
 *
 * 参数:
 *   fd            已连接的 RTSP TCP socket。
 *   cseq          请求中的 CSeq。
 *   extra_headers 额外响应头字符串，可为 NULL。
 *
 * 返回值:
 *   无。
 */
static void send_simple_response(int fd, int cseq, const char *extra_headers)
{
    char response[RTSP_RESPONSE_SIZE];
    snprintf(response,
             sizeof(response),
             "RTSP/1.0 200 OK\r\n"
             "CSeq: %d\r\n"
             "%s"
             "\r\n",
             cseq,
             extra_headers ? extra_headers : "");
    send_all(fd, response, strlen(response));
}

/*
 * send_describe_response
 * 响应 DESCRIBE，请求端通过 SDP 获得 H.264 payload type 和参数集信息。
 *
 * 参数:
 *   server RTSP 服务上下文，提供端口、路径和 SDP H.264 参数。
 *   fd     已连接的 RTSP TCP socket。
 *   cseq   请求中的 CSeq。
 *
 * 返回值:
 *   无。
 */
static void send_describe_response(rtsp_h264_server_t *server, int fd, int cseq)
{
    char sdp[1024];
    char fmtp[512];
    char local_ip[INET_ADDRSTRLEN];

    get_rtsp_local_ip(fd, local_ip, sizeof(local_ip));

    if (server->sprop_parameter_sets[0]) {
        snprintf(fmtp,
                 sizeof(fmtp),
                 "a=fmtp:%d packetization-mode=1;profile-level-id=%s;sprop-parameter-sets=%s\r\n",
                 RTP_H264_PAYLOAD_TYPE,
                 server->profile_level_id,
                 server->sprop_parameter_sets);
    } else {
        snprintf(fmtp,
                 sizeof(fmtp),
                 "a=fmtp:%d packetization-mode=1;profile-level-id=%s\r\n",
                 RTP_H264_PAYLOAD_TYPE,
                 server->profile_level_id);
    }

    snprintf(sdp,
             sizeof(sdp),
             "v=0\r\n"
             "o=- 0 0 IN IP4 %s\r\n"
             "s=RK3566 H264 Stream\r\n"
             "c=IN IP4 %s\r\n"
             "t=0 0\r\n"
             "a=control:*\r\n"
             "m=video 0 RTP/AVP %d\r\n"
             "a=rtpmap:%d H264/90000\r\n"
             "%s"
             "a=control:trackID=0\r\n",
             local_ip,
             local_ip,
             RTP_H264_PAYLOAD_TYPE,
             RTP_H264_PAYLOAD_TYPE,
             fmtp);

    char response[RTSP_RESPONSE_SIZE];
    snprintf(response,
             sizeof(response),
             "RTSP/1.0 200 OK\r\n"
             "CSeq: %d\r\n"
             "Content-Type: application/sdp\r\n"
             "Content-Base: rtsp://%s:%d/%s/\r\n"
             "Content-Length: %zu\r\n"
             "\r\n"
             "%s",
             cseq,
             local_ip,
             server->port,
             server->path,
             strlen(sdp),
             sdp);

    send_all(fd, response, strlen(response));
    fprintf(stderr, "rtsp: DESCRIBE SDP connection_ip=%s\n", local_ip);
}

/*
 * disconnect_client
 * 断开一个客户端，并清空它的 PLAY/目标 RTP 地址状态。
 *
 * 参数:
 *   server RTSP 服务上下文。
 *   client 要断开的客户端槽位。
 *
 * 返回值:
 *   无。
 */
static void disconnect_client(rtsp_h264_server_t *server, rtsp_h264_client_t *client)
{
    int fd = -1;

    pthread_mutex_lock(&server->mutex);
    client->playing = 0;
    client->rtp_addr_len = 0;
    client->active = 0;
    fd = client->fd;
    client->fd = -1;
    pthread_mutex_unlock(&server->mutex);

    if (fd >= 0) {
        shutdown(fd, SHUT_RDWR);
        close(fd);
    }
}

/*
 * handle_setup
 * 处理 SETUP：记录这个客户端的 RTP 端口，并返回服务端 RTP/RTCP 端口。
 *
 * 参数:
 *   server  RTSP 服务上下文。
 *   client  当前客户端槽位。
 *   request RTSP SETUP 请求字符串。
 *   fd      当前客户端 RTSP TCP socket。
 *   cseq    请求中的 CSeq。
 *
 * 返回值:
 *   无。
 */
static void handle_setup(rtsp_h264_server_t *server,
                         rtsp_h264_client_t *client,
                         const char *request,
                         int fd,
                         int cseq)
{
    int client_rtp_port = 0;
    int client_rtcp_port = 0;

    if (parse_client_ports(request, &client_rtp_port, &client_rtcp_port) < 0) {
        fprintf(stderr, "rtsp: SETUP missing client_port, session=%s\n", client->session_id);
        send_simple_response(fd, cseq, "Unsupported: missing client_port\r\n");
        return;
    }

    struct sockaddr_in peer;
    socklen_t peer_len = sizeof(peer);
    if (getpeername(fd, (struct sockaddr *)&peer, &peer_len) < 0) {
        perror("rtsp getpeername");
        return;
    }

    struct sockaddr_in rtp_addr = peer;
    rtp_addr.sin_port = htons((uint16_t)client_rtp_port);

    pthread_mutex_lock(&server->mutex);
    memset(&client->rtp_addr, 0, sizeof(client->rtp_addr));
    memcpy(&client->rtp_addr, &rtp_addr, sizeof(rtp_addr));
    client->rtp_addr_len = sizeof(rtp_addr);
    client->playing = 0;
    pthread_mutex_unlock(&server->mutex);

    struct sockaddr_in local_rtp;
    struct sockaddr_in local_rtcp;
    socklen_t local_len = sizeof(local_rtp);
    uint16_t server_rtp_port = 0;
    uint16_t server_rtcp_port = 0;

    if (getsockname(server->rtp_fd, (struct sockaddr *)&local_rtp, &local_len) == 0) {
        server_rtp_port = ntohs(local_rtp.sin_port);
    }
    local_len = sizeof(local_rtcp);
    if (getsockname(server->rtcp_fd, (struct sockaddr *)&local_rtcp, &local_len) == 0) {
        server_rtcp_port = ntohs(local_rtcp.sin_port);
    }

    char peer_ip[INET_ADDRSTRLEN];
    sockaddr_to_ip_string((const struct sockaddr *)&peer, peer_ip, sizeof(peer_ip));
    fprintf(stderr,
            "rtsp: SETUP client_ip=%s client_port=%d-%d server_port=%u-%u session=%s\n",
            peer_ip,
            client_rtp_port,
            client_rtcp_port,
            server_rtp_port,
            server_rtcp_port,
            client->session_id);

    char headers[512];
    snprintf(headers,
             sizeof(headers),
             "Transport: RTP/AVP;unicast;client_port=%d-%d;server_port=%u-%u\r\n"
             "Session: %s\r\n",
             client_rtp_port,
             client_rtcp_port,
             server_rtp_port,
             server_rtcp_port,
             client->session_id);
    send_simple_response(fd, cseq, headers);
}

/*
 * handle_rtsp_request
 * 分发 OPTIONS/DESCRIBE/SETUP/PLAY/TEARDOWN，维护播放状态。
 *
 * 参数:
 *   server  RTSP 服务上下文。
 *   client  当前客户端槽位。
 *   request 收到的一条 RTSP 请求字符串。
 *
 * 返回值:
 *   无。
 */
static void handle_rtsp_request(rtsp_h264_server_t *server,
                                rtsp_h264_client_t *client,
                                const char *request)
{
    int cseq = parse_cseq(request);
    int fd = client->fd;

    if (strncmp(request, "OPTIONS", 7) == 0) {
        fprintf(stderr, "rtsp: received OPTIONS cseq=%d session=%s\n", cseq, client->session_id);
        send_simple_response(fd,
                             cseq,
                             "Public: OPTIONS, DESCRIBE, SETUP, PLAY, TEARDOWN\r\n");
    } else if (strncmp(request, "DESCRIBE", 8) == 0) {
        fprintf(stderr, "rtsp: received DESCRIBE cseq=%d session=%s\n", cseq, client->session_id);
        send_describe_response(server, fd, cseq);
    } else if (strncmp(request, "SETUP", 5) == 0) {
        fprintf(stderr, "rtsp: received SETUP cseq=%d session=%s\n", cseq, client->session_id);
        handle_setup(server, client, request, fd, cseq);
    } else if (strncmp(request, "PLAY", 4) == 0) {
        char headers[128];
        int playing = 0;

        pthread_mutex_lock(&server->mutex);
        client->playing = client->rtp_addr_len > 0;
        playing = client->playing;
        pthread_mutex_unlock(&server->mutex);

        fprintf(stderr,
                "rtsp: received PLAY cseq=%d session=%s playing=%d request_idr=%d\n",
                cseq,
                client->session_id,
                playing,
                playing && server->request_idr ? 1 : 0);

        if (playing && server->request_idr) {
            server->request_idr(server->request_idr_opaque);
        }

        snprintf(headers, sizeof(headers), "Session: %s\r\n", client->session_id);
        send_simple_response(fd, cseq, headers);
    } else if (strncmp(request, "TEARDOWN", 8) == 0) {
        char headers[128];
        fprintf(stderr, "rtsp: received TEARDOWN cseq=%d session=%s\n", cseq, client->session_id);
        snprintf(headers, sizeof(headers), "Session: %s\r\n", client->session_id);
        send_simple_response(fd, cseq, headers);
        disconnect_client(server, client);
    } else {
        send_simple_response(fd, cseq, "");
    }
}

/*
 * client_is_active
 * 线程安全读取客户端槽位是否仍然有效。
 *
 * 参数:
 *   server RTSP 服务上下文。
 *   client 要检查的客户端槽位。
 *
 * 返回值:
 *   1 表示客户端槽位仍处于 active 状态。
 *   0 表示客户端已经断开或被释放。
 */
static int client_is_active(rtsp_h264_server_t *server, rtsp_h264_client_t *client)
{
    int active;

    pthread_mutex_lock(&server->mutex);
    active = client->active;
    pthread_mutex_unlock(&server->mutex);

    return active;
}

typedef struct rtsp_client_thread_arg {
    rtsp_h264_server_t *server;
    rtsp_h264_client_t *client;
} rtsp_client_thread_arg_t;

/*
 * rtsp_client_thread
 * 单个播放器的 RTSP 控制线程，负责接收请求并更新该客户端状态。
 *
 * 参数:
 *   arg 线程入口参数，实际类型为 rtsp_client_thread_arg_t *。
 *
 * 返回值:
 *   始终返回 NULL。
 */
static void *rtsp_client_thread(void *arg)
{
    rtsp_client_thread_arg_t *thread_arg = (rtsp_client_thread_arg_t *)arg;
    rtsp_h264_server_t *server = thread_arg->server;
    rtsp_h264_client_t *client = thread_arg->client;
    int fd = client->fd;

    free(thread_arg);

    fprintf(stderr, "rtsp: client connected, session=%s\n", client->session_id);

    while (server->running) {
        char request[RTSP_RECV_BUFFER_SIZE];
        ssize_t n = recv(fd, request, sizeof(request) - 1, 0);

        if (n <= 0) {
            break;
        }

        request[n] = '\0';
        handle_rtsp_request(server, client, request);

        if (!client_is_active(server, client)) {
            break;
        }
    }

    fprintf(stderr, "rtsp: client disconnected, session=%s\n", client->session_id);
    disconnect_client(server, client);
    return NULL;
}

/*
 * reap_inactive_clients
 * 回收已经退出但还未 join 的客户端线程，让槽位可以复用。
 *
 * 参数:
 *   server RTSP 服务上下文。
 *
 * 返回值:
 *   无。
 */
static void reap_inactive_clients(rtsp_h264_server_t *server)
{
    for (int i = 0; i < RTSP_H264_MAX_CLIENTS; i++) {
        int should_join = 0;
        pthread_t thread;

        pthread_mutex_lock(&server->mutex);
        if (!server->clients[i].active && server->clients[i].thread_started) {
            should_join = 1;
            thread = server->clients[i].thread;
            server->clients[i].thread_started = 0;
        }
        pthread_mutex_unlock(&server->mutex);

        if (should_join) {
            pthread_join(thread, NULL);
        }
    }
}

/*
 * reserve_client
 * 从固定客户端表中找一个空槽，初始化后交给 accept 线程启动控制线程。
 *
 * 参数:
 *   server RTSP 服务上下文。
 *   fd     新 accept 到的 RTSP TCP socket。
 *
 * 返回值:
 *   成功时返回可用客户端槽位。
 *   没有空槽时返回 NULL。
 */
static rtsp_h264_client_t *reserve_client(rtsp_h264_server_t *server,
                                          int fd,
                                          const struct sockaddr *peer_addr,
                                          socklen_t peer_addr_len)
{
    rtsp_h264_client_t *client = NULL;

    pthread_mutex_lock(&server->mutex);
    for (int i = 0; i < RTSP_H264_MAX_CLIENTS; i++) {
        if (!server->clients[i].active && !server->clients[i].thread_started) {
            client = &server->clients[i];
            memset(client, 0, sizeof(*client));
            client->fd = fd;
            client->active = 1;
            client->thread_started = 1;
            client->seq = 1;
            if (peer_addr && peer_addr_len <= sizeof(client->peer_addr)) {
                memcpy(&client->peer_addr, peer_addr, peer_addr_len);
                client->peer_addr_len = peer_addr_len;
            }
            client->connected_at_unix = (int64_t)time(NULL);
            client->connected_monotonic = monotonic_seconds();
            snprintf(client->session_id,
                     sizeof(client->session_id),
                     "%08lu",
                     server->next_session_id++);
            break;
        }
    }
    pthread_mutex_unlock(&server->mutex);

    return client;
}

/*
 * release_reserved_client
 * 客户端线程创建失败时释放刚占用的槽位。
 *
 * 参数:
 *   server RTSP 服务上下文。
 *   client 之前 reserve_client 取得但还未成功运行的客户端槽位。
 *
 * 返回值:
 *   无。
 */
static void release_reserved_client(rtsp_h264_server_t *server, rtsp_h264_client_t *client)
{
    pthread_mutex_lock(&server->mutex);
    client->active = 0;
    client->playing = 0;
    client->thread_started = 0;
    client->rtp_addr_len = 0;
    client->fd = -1;
    pthread_mutex_unlock(&server->mutex);
}

/*
 * rtsp_thread
 * RTSP accept 线程：接收新 TCP 连接，并为每个客户端创建控制线程。
 *
 * 参数:
 *   arg 线程入口参数，实际类型为 rtsp_h264_server_t *。
 *
 * 返回值:
 *   始终返回 NULL。
 */
static void *rtsp_thread(void *arg)
{
    rtsp_h264_server_t *server = (rtsp_h264_server_t *)arg;

    while (server->running) {
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(server->listen_fd, &rfds);

        struct timeval tv;
        tv.tv_sec = 0;
        tv.tv_usec = 200000;

        int ret = select(server->listen_fd + 1, &rfds, NULL, NULL, &tv);
        if (ret < 0) {
            if (errno == EINTR) {
                continue;
            }
            perror("rtsp select");
            break;
        }

        if (ret == 0) {
            continue;
        }

        if (FD_ISSET(server->listen_fd, &rfds)) {
            struct sockaddr_storage peer_addr;
            socklen_t peer_addr_len = sizeof(peer_addr);
            memset(&peer_addr, 0, sizeof(peer_addr));
            int fd = accept(server->listen_fd,
                            (struct sockaddr *)&peer_addr,
                            &peer_addr_len);
            if (fd >= 0) {
                reap_inactive_clients(server);

                rtsp_h264_client_t *client = reserve_client(
                    server, fd, (const struct sockaddr *)&peer_addr, peer_addr_len);
                if (!client) {
                    fprintf(stderr, "rtsp: too many clients, reject new connection\n");
                    close(fd);
                    continue;
                }

                rtsp_client_thread_arg_t *thread_arg = malloc(sizeof(*thread_arg));
                if (!thread_arg) {
                    perror("rtsp malloc client thread arg");
                    release_reserved_client(server, client);
                    close(fd);
                    continue;
                }

                thread_arg->server = server;
                thread_arg->client = client;

                if (pthread_create(&client->thread, NULL, rtsp_client_thread, thread_arg) != 0) {
                    perror("rtsp client pthread_create");
                    free(thread_arg);
                    release_reserved_client(server, client);
                    close(fd);
                    continue;
                }
            }
        }
    }

    reap_inactive_clients(server);
    return NULL;
}

/*
 * rtsp_h264_server_init
 * 初始化 RTSP 服务端、RTP/RTCP socket，并启动控制线程。
 *
 * 参数:
 *   server RTSP 服务上下文，函数会初始化其中字段并启动内部线程。
 *   cfg    RTSP 服务配置，包括端口、路径、fps、SPS/PPS 和 IDR 回调。
 *
 * 返回值:
 *   0  表示初始化成功。
 *  -1  表示参数非法、锁/条件变量初始化失败、socket 创建失败或线程创建失败。
 */
int rtsp_h264_server_init(rtsp_h264_server_t *server,
                          const rtsp_h264_server_config_t *cfg)
{
    if (!server || !cfg) {
        return -1;
    }

    memset(server, 0, sizeof(*server));
    server->listen_fd = -1;
    server->rtp_fd = -1;
    server->rtcp_fd = -1;
    server->port = cfg->port > 0 ? cfg->port : 8554;
    server->fps = cfg->fps > 0 ? cfg->fps : 30;
    server->timestamp = 0x12345678u;
    server->ssrc = 0x13572468u;
    server->next_session_id = 1;
    server->request_idr = cfg->request_idr;
    server->request_idr_opaque = cfg->request_idr_opaque;
    for (int i = 0; i < RTSP_H264_MAX_CLIENTS; i++) {
        server->clients[i].fd = -1;
    }

    const char *path = cfg->path ? cfg->path : "live";
    while (*path == '/') {
        path++;
    }
    snprintf(server->path, sizeof(server->path), "%s", *path ? path : "live");

    build_sdp_params(server, cfg->extra_data, cfg->extra_data_size);
    if (pthread_mutex_init(&server->mutex, NULL) != 0) {
        perror("rtsp pthread_mutex_init");
        return -1;
    }
    server->mutex_initialized = 1;
    if (pthread_cond_init(&server->packet_cond, NULL) != 0) {
        perror("rtsp pthread_cond_init packet");
        rtsp_h264_server_deinit(server);
        return -1;
    }
    server->packet_cond_initialized = 1;
    server->packet_capacity = H264_PACKET_QUEUE_CAPACITY;

    server->listen_fd = make_tcp_server_socket(server->port);
    if (server->listen_fd < 0) {
        rtsp_h264_server_deinit(server);
        return -1;
    }

    uint16_t rtp_port = 0;
    uint16_t rtcp_port = 0;
    server->rtp_fd = make_udp_socket(&rtp_port);
    server->rtcp_fd = make_udp_socket(&rtcp_port);
    if (server->rtp_fd < 0 || server->rtcp_fd < 0) {
        rtsp_h264_server_deinit(server);
        return -1;
    }

    server->running = 1;
    if (pthread_create(&server->rtp_thread, NULL, rtp_sender_thread, server) != 0) {
        perror("rtp sender pthread_create");
        rtsp_h264_server_deinit(server);
        return -1;
    }
    server->rtp_thread_started = 1;

    if (pthread_create(&server->thread, NULL, rtsp_thread, server) != 0) {
        perror("rtsp pthread_create");
        rtsp_h264_server_deinit(server);
        return -1;
    }
    server->thread_started = 1;

    fprintf(stderr,
            "rtsp: listening on rtsp://0.0.0.0:%d/%s (RTP local ports %u-%u, max_clients=%d)\n",
            server->port,
            server->path,
            rtp_port,
            rtcp_port,
            RTSP_H264_MAX_CLIENTS);

    return 0;
}

/*
 * rtsp_h264_server_deinit
 * 停止控制线程，关闭客户端、监听和 RTP/RTCP socket。
 *
 * 参数:
 *   server 要释放的 RTSP 服务上下文。传入 NULL 时函数直接返回。
 *
 * 返回值:
 *   无。
 */
void rtsp_h264_server_deinit(rtsp_h264_server_t *server)
{
    if (!server) {
        return;
    }

    if (server->mutex_initialized) {
        pthread_mutex_lock(&server->mutex);
        server->running = 0;
        clear_h264_packet_queue_locked(server);
        if (server->packet_cond_initialized) {
            pthread_cond_broadcast(&server->packet_cond);
        }
        pthread_mutex_unlock(&server->mutex);
    } else {
        server->running = 0;
    }

    if (server->rtp_thread_started) {
        pthread_join(server->rtp_thread, NULL);
        server->rtp_thread_started = 0;
    }

    if (server->thread_started) {
        pthread_join(server->thread, NULL);
        server->thread_started = 0;
    }

    for (int i = 0; i < RTSP_H264_MAX_CLIENTS; i++) {
        int fd = -1;

        pthread_mutex_lock(&server->mutex);
        fd = server->clients[i].fd;
        pthread_mutex_unlock(&server->mutex);

        if (fd >= 0) {
            shutdown(fd, SHUT_RDWR);
        }
    }

    for (int i = 0; i < RTSP_H264_MAX_CLIENTS; i++) {
        int should_join = 0;
        pthread_t thread;

        pthread_mutex_lock(&server->mutex);
        if (server->clients[i].thread_started) {
            should_join = 1;
            thread = server->clients[i].thread;
            server->clients[i].thread_started = 0;
        }
        pthread_mutex_unlock(&server->mutex);

        if (should_join) {
            pthread_join(thread, NULL);
        }
    }

    if (server->listen_fd >= 0) {
        close(server->listen_fd);
        server->listen_fd = -1;
    }
    if (server->rtp_fd >= 0) {
        close(server->rtp_fd);
        server->rtp_fd = -1;
    }
    if (server->rtcp_fd >= 0) {
        close(server->rtcp_fd);
        server->rtcp_fd = -1;
    }

    if (server->packet_cond_initialized) {
        pthread_cond_destroy(&server->packet_cond);
        server->packet_cond_initialized = 0;
    }

    if (server->mutex_initialized) {
        pthread_mutex_destroy(&server->mutex);
        server->mutex_initialized = 0;
    }
}

/*
 * has_playing_client_locked
 * 在持有 server->mutex 时检查是否至少有一个客户端处于 PLAY 状态。
 *
 * 参数:
 *   server RTSP 服务上下文。调用者必须已经持有 server->mutex。
 *
 * 返回值:
 *   1 表示至少有一个客户端 active、playing 且 RTP 地址有效。
 *   0 表示没有可发送的 PLAY 客户端。
 */
static int has_playing_client_locked(rtsp_h264_server_t *server)
{
    for (int i = 0; i < RTSP_H264_MAX_CLIENTS; i++) {
        rtsp_h264_client_t *client = &server->clients[i];
        if (client->active && client->playing && client->rtp_addr_len > 0) {
            return 1;
        }
    }

    return 0;
}

typedef struct h264_frame_send_stats {
    uint32_t timestamp;
    unsigned int nal_count;
    unsigned int rtp_packets;
    unsigned int client_packets;
    unsigned int marker_packets;
    int last_marker;
    int sent_idr;
    int have_seq;
    uint16_t seq_start;
    uint16_t seq_end;
    char seq_session[32];
    unsigned long thread_id;
} h264_frame_send_stats_t;

/*
 * rtp_timestamp_step
 * 根据视频帧率计算每帧 RTP timestamp 的递增值。
 *
 * 参数:
 *   server RTSP 服务上下文。
 *
 * 返回值:
 *   RTP timestamp 步进值，H.264 RTP 时钟固定按 90000Hz 计算。
 */
static uint32_t rtp_timestamp_step(const rtsp_h264_server_t *server)
{
    int fps = server->fps > 0 ? server->fps : 30;
    return (uint32_t)(90000 / fps);
}

/*
 * record_frame_seq
 * 记录一帧中某个客户端的 RTP sequence 起止范围，供调试日志使用。
 *
 * 参数:
 *   stats  当前 H.264 帧发送统计，可为 NULL。
 *   client 当前发送目标客户端。
 *   seq    本次发送使用的 RTP sequence。
 *
 * 返回值:
 *   无。
 */
static void record_frame_seq(h264_frame_send_stats_t *stats,
                             const rtsp_h264_client_t *client,
                             uint16_t seq)
{
    if (!stats || !client) {
        return;
    }

    if (!stats->have_seq) {
        stats->have_seq = 1;
        stats->seq_start = seq;
        stats->seq_end = seq;
        snprintf(stats->seq_session, sizeof(stats->seq_session), "%s", client->session_id);
        return;
    }

    if (strncmp(stats->seq_session, client->session_id, sizeof(stats->seq_session)) == 0) {
        stats->seq_end = seq;
    }
}

/*
 * send_rtp_packet_to_client
 * 组装 RTP 头并发送给一个客户端；marker 表示一帧的最后一个包。
 *
 * 参数:
 *   server       RTSP 服务上下文。
 *   client       目标客户端，必须已经设置 RTP 目标地址。
 *   payload      RTP payload 数据。
 *   payload_size RTP payload 字节数，不能超过 RTP_MAX_PAYLOAD_SIZE。
 *   timestamp    当前视频帧的 RTP timestamp。
 *   marker       是否设置 RTP marker bit。
 *   stats        当前帧发送统计，可为 NULL。
 *
 * 返回值:
 *   0  表示发送成功，并递增客户端 sequence。
 *  -1  表示 payload 过大、sendto 失败或短发送。
 */
static int send_rtp_packet_to_client(rtsp_h264_server_t *server,
                                     rtsp_h264_client_t *client,
                                     const uint8_t *payload,
                                     size_t payload_size,
                                     uint32_t timestamp,
                                     int marker,
                                     h264_frame_send_stats_t *stats)
{
    uint8_t packet[RTP_MAX_PACKET_SIZE];
    uint16_t seq = client->seq;
    uint8_t payload_type = (uint8_t)((marker ? 0x80 : 0x00) | RTP_H264_PAYLOAD_TYPE);

    if (payload_size > RTP_MAX_PAYLOAD_SIZE) {
        return -1;
    }

    packet[0] = 0x80;
    packet[1] = payload_type;
    packet[2] = (uint8_t)(seq >> 8);
    packet[3] = (uint8_t)(seq & 0xff);
    packet[4] = (uint8_t)(timestamp >> 24);
    packet[5] = (uint8_t)(timestamp >> 16);
    packet[6] = (uint8_t)(timestamp >> 8);
    packet[7] = (uint8_t)(timestamp & 0xff);
    packet[8] = (uint8_t)(server->ssrc >> 24);
    packet[9] = (uint8_t)(server->ssrc >> 16);
    packet[10] = (uint8_t)(server->ssrc >> 8);
    packet[11] = (uint8_t)(server->ssrc & 0xff);

    memcpy(packet + RTP_HEADER_SIZE, payload, payload_size);

    ssize_t sent = sendto(server->rtp_fd,
                          packet,
                          RTP_HEADER_SIZE + payload_size,
                          0,
                          (const struct sockaddr *)&client->rtp_addr,
                          client->rtp_addr_len);
    if (sent < 0) {
        return -1;
    }
    if ((size_t)sent != RTP_HEADER_SIZE + payload_size) {
        errno = EIO;
        return -1;
    }

    fprintf(stderr,
            "rtp: packet session=%s seq=%u timestamp=%u marker=%d pt=%u raw_pt=0x%02x payload=%zu thread=%lu\n",
            client->session_id,
            (unsigned int)seq,
            (unsigned int)timestamp,
            marker ? 1 : 0,
            (unsigned int)(packet[1] & 0x7f),
            (unsigned int)packet[1],
            payload_size,
            stats ? stats->thread_id : (unsigned long)pthread_self());

    record_frame_seq(stats, client, seq);
    client->seq++;
    client->rtp_packets_sent++;
    server->rtp_packets_sent++;
    return 0;
}

/*
 * send_rtp_packet_locked
 * 在持有 server->mutex 时把同一个 RTP payload 分发给所有正在 PLAY 的客户端。
 *
 * 参数:
 *   server       RTSP 服务上下文。调用者必须已经持有 server->mutex。
 *   payload      RTP payload 数据。
 *   payload_size RTP payload 字节数。
 *   timestamp    当前视频帧的 RTP timestamp。
 *   marker       是否设置 RTP marker bit。
 *   stats        当前帧发送统计，可为 NULL。
 *
 * 返回值:
 *   0  表示至少成功发送给一个客户端。
 *  -1  表示没有可发送客户端或全部发送失败。
 */
static int send_rtp_packet_locked(rtsp_h264_server_t *server,
                                  const uint8_t *payload,
                                  size_t payload_size,
                                  uint32_t timestamp,
                                  int marker,
                                  h264_frame_send_stats_t *stats)
{
    int sent_any = 0;
    unsigned int clients_sent = 0;

    for (int i = 0; i < RTSP_H264_MAX_CLIENTS; i++) {
        rtsp_h264_client_t *client = &server->clients[i];

        if (!client->active || !client->playing || client->rtp_addr_len == 0) {
            continue;
        }

        if (send_rtp_packet_to_client(server,
                                      client,
                                      payload,
                                      payload_size,
                                      timestamp,
                                      marker,
                                      stats) < 0) {
            fprintf(stderr,
                    "rtp: sendto failed session=%s errno=%d\n",
                    client->session_id,
                    errno);
            client->playing = 0;
            continue;
        }

        sent_any = 1;
        clients_sent++;
    }

    if (sent_any && stats) {
        stats->rtp_packets++;
        stats->client_packets += clients_sent;
        if (marker) {
            stats->marker_packets++;
        }
        stats->last_marker = marker ? 1 : 0;
    }

    return sent_any ? 0 : -1;
}

/*
 * send_rtp_packet_from_sender
 * RTP sender 线程中使用的发包入口，内部负责加锁并检查播放客户端。
 *
 * 参数:
 *   server       RTSP 服务上下文。
 *   payload      RTP payload 数据。
 *   payload_size RTP payload 字节数。
 *   timestamp    当前视频帧的 RTP timestamp。
 *   marker       是否设置 RTP marker bit。
 *   stats        当前帧发送统计，可为 NULL。
 *
 * 返回值:
 *   0  表示至少发送给一个客户端。
 *  -1  表示当前不能发送或发送失败。
 */
static int send_rtp_packet_from_sender(rtsp_h264_server_t *server,
                                       const uint8_t *payload,
                                       size_t payload_size,
                                       uint32_t timestamp,
                                       int marker,
                                       h264_frame_send_stats_t *stats)
{
    int ret = -1;

    pthread_mutex_lock(&server->mutex);
    if (server->running && server->rtp_fd >= 0 && has_playing_client_locked(server)) {
        ret = send_rtp_packet_locked(server, payload, payload_size, timestamp, marker, stats);
    }
    pthread_mutex_unlock(&server->mutex);

    return ret;
}

/*
 * send_h264_nal_from_sender
 * 发送单个 H.264 NAL；小包直接发，大 NAL 使用 FU-A 分片。
 *
 * 参数:
 *   server    RTSP 服务上下文。
 *   nal       H.264 NAL 数据，不包含 Annex-B 起始码。
 *   nal_size  NAL 数据字节数。
 *   timestamp 当前视频帧的 RTP timestamp。
 *   marker    是否把这个 NAL 的最后一个 RTP 包标记为一帧结束。
 *   stats     当前帧发送统计，可为 NULL。
 *
 * 返回值:
 *   0  表示 NAL 发送成功。
 *  -1  表示参数非法或任一 RTP 包发送失败。
 */
static int send_h264_nal_from_sender(rtsp_h264_server_t *server,
                                     const uint8_t *nal,
                                     size_t nal_size,
                                     uint32_t timestamp,
                                     int marker,
                                     h264_frame_send_stats_t *stats)
{
    if (!nal || nal_size == 0) {
        return -1;
    }

    uint8_t nal_header = nal[0];
    uint8_t nal_type = (uint8_t)(nal_header & 0x1f);
    const char *mode = nal_size <= RTP_MAX_PAYLOAD_SIZE ? "single" : "fu-a";

    if (stats) {
        stats->nal_count++;
        if (nal_type == 5) {
            stats->sent_idr = 1;
        }
    }

    fprintf(stderr,
            "h264: nal type=%u size=%zu mode=%s timestamp=%u final_marker=%d thread=%lu\n",
            (unsigned int)nal_type,
            nal_size,
            mode,
            (unsigned int)timestamp,
            marker ? 1 : 0,
            stats ? stats->thread_id : (unsigned long)pthread_self());

    if (nal_size <= RTP_MAX_PAYLOAD_SIZE) {
        return send_rtp_packet_from_sender(server, nal, nal_size, timestamp, marker, stats);
    }

    uint8_t fu_payload[RTP_MAX_PAYLOAD_SIZE];
    uint8_t fu_indicator = (uint8_t)((nal_header & 0xe0) | 28);
    size_t offset = 1;
    const size_t max_fu_data = RTP_MAX_PAYLOAD_SIZE - 2;

    while (offset < nal_size) {
        size_t chunk = nal_size - offset;
        int start = offset == 1;

        if (chunk > max_fu_data) {
            chunk = max_fu_data;
        }
        int end = offset + chunk >= nal_size;

        fu_payload[0] = fu_indicator;
        fu_payload[1] = nal_type;
        if (start) {
            fu_payload[1] |= 0x80;
        }
        if (end) {
            fu_payload[1] |= 0x40;
        }

        memcpy(fu_payload + 2, nal + offset, chunk);

        if (send_rtp_packet_from_sender(server,
                                        fu_payload,
                                        chunk + 2,
                                        timestamp,
                                        end && marker,
                                        stats) < 0) {
            return -1;
        }

        offset += chunk;
    }

    return 0;
}

/*
 * has_more_h264_nals
 * 判断当前位置之后是否还有有效 H.264 NAL。
 *
 * 参数:
 *   p   搜索起始位置。
 *   end 搜索结束位置，指向数据末尾后一字节。
 *
 * 返回值:
 *   1 表示后续还有至少一个有效 NAL。
 *   0 表示没有更多 NAL。
 */
static int has_more_h264_nals(const uint8_t *p, const uint8_t *end)
{
    while (p < end) {
        int start_size = 0;
        const uint8_t *start = find_start_code(p, end, &start_size);
        if (!start) {
            return 0;
        }

        const uint8_t *nal = start + start_size;
        int next_start_size = 0;
        const uint8_t *next = find_start_code(nal, end, &next_start_size);
        const uint8_t *nal_end = next ? next : end;

        while (nal_end > nal && nal_end[-1] == 0x00) {
            nal_end--;
        }

        if (nal < nal_end) {
            return 1;
        }

        p = nal_end;
    }

    return 0;
}

/*
 * send_h264_packet_from_sender
 * 将一段 Annex-B H.264 数据拆成 NAL，并按 RTP/H.264 负载格式发送。
 *
 * 参数:
 *   server RTSP 服务上下文。
 *   data   H.264 数据，可以是 Annex-B 数据，也可以是不带起始码的单个 NAL。
 *   size   H.264 数据字节数。
 *
 * 返回值:
 *   0  表示处理完成；没有播放客户端时也返回 0。
 *  -1  表示参数非法。
 */
static int send_h264_packet_from_sender(rtsp_h264_server_t *server,
                                        const uint8_t *data,
                                        size_t size)
{
    if (!server || !data || size == 0) {
        return -1;
    }

    pthread_mutex_lock(&server->mutex);
    int can_send = server->running && server->rtp_fd >= 0 && has_playing_client_locked(server);
    pthread_mutex_unlock(&server->mutex);
    if (!can_send) {
        return 0;
    }

    const uint8_t *end = data + size;
    const uint8_t *p = data;
    int sent_any = 0;
    uint32_t frame_timestamp = server->timestamp;
    h264_frame_send_stats_t stats;

    memset(&stats, 0, sizeof(stats));
    stats.timestamp = frame_timestamp;
    stats.thread_id = (unsigned long)pthread_self();

    while (p < end) {
        int start_size = 0;
        const uint8_t *start = find_start_code(p, end, &start_size);
        if (!start) {
            if (!sent_any) {
                unsigned int before_packets = stats.rtp_packets;
                int ret = send_h264_nal_from_sender(server,
                                                    data,
                                                    size,
                                                    frame_timestamp,
                                                    1,
                                                    &stats);
                if (ret == 0 || stats.rtp_packets > before_packets) {
                    sent_any = 1;
                }
            }
            break;
        }

        const uint8_t *nal = start + start_size;
        int next_start_size = 0;
        const uint8_t *next = find_start_code(nal, end, &next_start_size);
        const uint8_t *nal_end = next ? next : end;

        while (nal_end > nal && nal_end[-1] == 0x00) {
            nal_end--;
        }

        if (nal < nal_end) {
            int marker = !has_more_h264_nals(nal_end, end);
            unsigned int before_packets = stats.rtp_packets;
            int ret = send_h264_nal_from_sender(server,
                                                nal,
                                                (size_t)(nal_end - nal),
                                                frame_timestamp,
                                                marker,
                                                &stats);
            if (ret == 0 || stats.rtp_packets > before_packets) {
                sent_any = 1;
            }
        }

        p = nal_end;
    }

    if (sent_any) {
        unsigned long frame_no = server->h264_frames_sent + 1;
        uint32_t ts_step = rtp_timestamp_step(server);

        server->h264_frames_sent++;
        server->timestamp += ts_step;

        fprintf(stderr,
                "rtp: frame=%lu thread=%lu timestamp=%u nal_count=%u rtp_packets=%u client_packets=%u seq_session=%s seq_start=%u seq_end=%u marker_only_last=%s marker_packets=%u last_marker=%d next_timestamp=%u sent_idr=%s\n",
                frame_no,
                stats.thread_id,
                (unsigned int)frame_timestamp,
                stats.nal_count,
                stats.rtp_packets,
                stats.client_packets,
                stats.have_seq ? stats.seq_session : "none",
                stats.have_seq ? (unsigned int)stats.seq_start : 0,
                stats.have_seq ? (unsigned int)stats.seq_end : 0,
                (stats.marker_packets == 1 && stats.last_marker == 1) ? "yes" : "no",
                stats.marker_packets,
                stats.last_marker,
                (unsigned int)server->timestamp,
                stats.sent_idr ? "yes" : "no");
    }

    return 0;
}

/*
 * rtp_sender_thread
 * RTP 发送线程：等待 H.264 packet 队列，出队后拆 NAL 并发送 RTP。
 *
 * 参数:
 *   arg 线程入口参数，实际类型为 rtsp_h264_server_t *。
 *
 * 返回值:
 *   始终返回 NULL。
 */
static void *rtp_sender_thread(void *arg)
{
    rtsp_h264_server_t *server = (rtsp_h264_server_t *)arg;
    unsigned long thread_id = (unsigned long)pthread_self();

    fprintf(stderr, "rtp: sender thread started thread=%lu\n", thread_id);

    while (1) {
        rtsp_h264_packet_t *packet = NULL;

        pthread_mutex_lock(&server->mutex);
        while (server->running && !server->packet_head) {
            pthread_cond_wait(&server->packet_cond, &server->mutex);
        }

        if (!server->running) {
            pthread_mutex_unlock(&server->mutex);
            break;
        }

        packet = pop_h264_packet_locked(server);
        pthread_mutex_unlock(&server->mutex);

        if (packet) {
            send_h264_packet_from_sender(server, packet->data, packet->size);
            free_h264_packet(packet);
        }
    }

    fprintf(stderr, "rtp: sender thread stopped thread=%lu\n", thread_id);
    return NULL;
}

/*
 * rtsp_h264_server_send_h264
 * 深拷贝 H.264 packet 入队；RTP sender 线程独占拆包、发包和时间戳。
 *
 * 参数:
 *   server RTSP 服务上下文。
 *   data   H.264 packet 数据地址。函数会深拷贝，不接管调用者内存。
 *   size   H.264 packet 数据大小。
 *
 * 返回值:
 *   0  表示入队成功，或当前没有播放客户端因此无需入队。
 *  -1  表示参数非法或内存分配失败。
 */
int rtsp_h264_server_send_h264(rtsp_h264_server_t *server,
                               const uint8_t *data,
                               size_t size)
{
    rtsp_h264_packet_t *packet = NULL;

    if (!server || !data || size == 0) {
        return -1;
    }

    pthread_mutex_lock(&server->mutex);
    if (!server->running || server->rtp_fd < 0 || !has_playing_client_locked(server)) {
        pthread_mutex_unlock(&server->mutex);
        return 0;
    }
    pthread_mutex_unlock(&server->mutex);

    packet = calloc(1, sizeof(*packet));
    if (!packet) {
        return -1;
    }

    packet->data = malloc(size);
    if (!packet->data) {
        free(packet);
        return -1;
    }

    memcpy(packet->data, data, size);
    packet->size = size;

    pthread_mutex_lock(&server->mutex);
    if (!server->running || server->rtp_fd < 0 || !has_playing_client_locked(server)) {
        pthread_mutex_unlock(&server->mutex);
        free_h264_packet(packet);
        return 0;
    }

    while (server->packet_count >= server->packet_capacity) {
        rtsp_h264_packet_t *old = pop_h264_packet_locked(server);
        if (!old) {
            break;
        }
        server->h264_packets_dropped++;
        fprintf(stderr,
                "rtp: h264 packet_queue full, dropped_oldest size=%zu dropped=%lu queued=%d thread=%lu\n",
                old->size,
                server->h264_packets_dropped,
                server->packet_count,
                (unsigned long)pthread_self());
        free_h264_packet(old);
    }

    if (server->packet_tail) {
        server->packet_tail->next = packet;
    } else {
        server->packet_head = packet;
    }
    server->packet_tail = packet;
    server->packet_count++;

    pthread_cond_signal(&server->packet_cond);
    pthread_mutex_unlock(&server->mutex);
    return 0;
}

/*
 * rtsp_h264_server_has_playing_client
 * 线程安全检查当前是否至少有一个客户端处于 PLAY 状态。
 *
 * 参数:
 *   server RTSP 服务上下文。
 *
 * 返回值:
 *   1 表示至少有一个可发送的 PLAY 客户端。
 *   0 表示没有播放客户端或 server 为空。
 */
int rtsp_h264_server_has_playing_client(rtsp_h264_server_t *server)
{
    int playing = 0;

    if (!server) {
        return 0;
    }

    pthread_mutex_lock(&server->mutex);
    playing = has_playing_client_locked(server);
    pthread_mutex_unlock(&server->mutex);

    return playing;
}

int rtsp_h264_server_clients_snapshot(rtsp_h264_server_t *server,
                                      rtsp_h264_clients_snapshot_t *snapshot)
{
    double now;
    if (!server || !snapshot) return -1;
    memset(snapshot, 0, sizeof(*snapshot));
    snapshot->capacity = RTSP_H264_MAX_CLIENTS;
    if (!server->mutex_initialized) return 0;

    now = monotonic_seconds();
    pthread_mutex_lock(&server->mutex);
    for (int i = 0; i < RTSP_H264_MAX_CLIENTS; i++) {
        rtsp_h264_client_t *client = &server->clients[i];
        rtsp_h264_client_info_t *info;
        if (!client->active) continue;

        info = &snapshot->clients[snapshot->client_count++];
        snapshot->active_clients++;
        if (client->playing && client->rtp_addr_len > 0) {
            snapshot->playing_clients++;
            snprintf(info->state, sizeof(info->state), "playing");
        } else if (client->rtp_addr_len > 0) {
            snprintf(info->state, sizeof(info->state), "setup");
        } else {
            snprintf(info->state, sizeof(info->state), "connected");
        }
        sockaddr_to_ip_string((const struct sockaddr *)&client->peer_addr,
                              info->ip, sizeof(info->ip));
        info->rtsp_port = sockaddr_port((const struct sockaddr *)&client->peer_addr);
        info->rtp_port = sockaddr_port((const struct sockaddr *)&client->rtp_addr);
        snprintf(info->session_id, sizeof(info->session_id), "%s", client->session_id);
        info->connected_at_unix = client->connected_at_unix;
        info->connected_seconds = client->connected_monotonic > 0.0
                                      ? now - client->connected_monotonic
                                      : 0.0;
        info->rtp_packets_sent = client->rtp_packets_sent;
    }
    pthread_mutex_unlock(&server->mutex);
    return 0;
}

int rtsp_h264_server_disconnect_client(rtsp_h264_server_t *server,
                                       const char *session_id)
{
    int fd = -1;
    int found = 0;
    char client_ip[RTSP_CLIENT_IP_MAX] = "0.0.0.0";

    if (!server || !session_id || !session_id[0] || !server->mutex_initialized) {
        return -1;
    }

    pthread_mutex_lock(&server->mutex);
    for (int i = 0; i < RTSP_H264_MAX_CLIENTS; i++) {
        rtsp_h264_client_t *client = &server->clients[i];
        if (!client->active || strcmp(client->session_id, session_id) != 0) continue;

        sockaddr_to_ip_string((const struct sockaddr *)&client->peer_addr,
                              client_ip, sizeof(client_ip));
        client->playing = 0;
        client->rtp_addr_len = 0;
        client->active = 0;
        fd = client->fd;
        client->fd = -1;
        found = 1;
        break;
    }
    pthread_mutex_unlock(&server->mutex);

    if (!found) return RTSP_H264_CLIENT_NOT_FOUND;
    if (fd >= 0) {
        shutdown(fd, SHUT_RDWR);
        close(fd);
    }
    fprintf(stderr, "rtsp: client disconnected by control, ip=%s session=%s\n",
            client_ip, session_id);
    return 0;
}

/*
 * rtsp_h264_server_rtp_packets_sent
 * 返回 RTP 包发送统计。
 *
 * 参数:
 *   server RTSP 服务上下文。
 *
 * 返回值:
 *   累计成功发送的 RTP 包数；server 为 NULL 时返回 0。
 */
unsigned long rtsp_h264_server_rtp_packets_sent(const rtsp_h264_server_t *server)
{
    return server ? server->rtp_packets_sent : 0;
}

/*
 * rtsp_h264_server_h264_frames_sent
 * 返回已送入 RTP 层的 H.264 帧统计。
 *
 * 参数:
 *   server RTSP 服务上下文。
 *
 * 返回值:
 *   累计成功送入 RTP 层的 H.264 帧数；server 为 NULL 时返回 0。
 */
unsigned long rtsp_h264_server_h264_frames_sent(const rtsp_h264_server_t *server)
{
    return server ? server->h264_frames_sent : 0;
}
