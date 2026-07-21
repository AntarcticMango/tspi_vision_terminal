#include "streaming/rtsp_h264_server.h"
#include "common/utils.h"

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

#include "common/logger.h"

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

#define RTSP_RECV_BUFFER_SIZE 4096
#define RTSP_RESPONSE_SIZE 4096
#define RTP_H264_PAYLOAD_TYPE 96
#define RTP_AAC_PAYLOAD_TYPE  97
#define RTP_HEADER_SIZE 12
#define RTP_MAX_PAYLOAD_SIZE 1200
#define RTP_MAX_PACKET_SIZE (RTP_HEADER_SIZE + RTP_MAX_PAYLOAD_SIZE)
#define H264_PACKET_QUEUE_CAPACITY 8
#define RTCP_SR_INTERVAL_US 5000000LL  /* 5 秒发送一次 RTCP SR */

/* RFC 3640 AAC-hbr AU-header 大小: 16-bit AU-headers-length + 16-bit AU-header */
#define AAC_AU_HEADER_SIZE 4

static const char g_base64_table[] =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

struct rtsp_h264_packet {
    uint8_t *data;
    size_t size;
    struct rtsp_h264_packet *next;
};

struct rtsp_audio_packet {
    uint8_t *data;
    size_t size;
    int64_t pts_us;
    struct rtsp_audio_packet *next;
};

/* NTP timestamp 使用 1900-01-01 epoch。 */
#define NTP_DELTA 2208988800ULL  /* 1970-01-01 与 1900-01-01 之间的秒数 */

static void write_u16_be(uint8_t *dst, uint16_t value)
{
    dst[0] = (uint8_t)(value >> 8);
    dst[1] = (uint8_t)(value & 0xff);
}

static void write_u32_be(uint8_t *dst, uint32_t value)
{
    dst[0] = (uint8_t)(value >> 24);
    dst[1] = (uint8_t)(value >> 16);
    dst[2] = (uint8_t)(value >> 8);
    dst[3] = (uint8_t)(value & 0xff);
}

/*
 * ============================
 * Packet 队列管理
 * ============================
 */

static void free_h264_packet(rtsp_h264_packet_t *packet)
{
    if (!packet) {
        return;
    }
    free(packet->data);
    free(packet);
}

static rtsp_h264_packet_t *pop_h264_packet_locked(rtsp_h264_server_t *server)
{
    rtsp_h264_packet_t *packet = server->video_packet_head;
    if (!packet) {
        return NULL;
    }
    server->video_packet_head = packet->next;
    if (!server->video_packet_head) {
        server->video_packet_tail = NULL;
    }
    packet->next = NULL;
    server->video_packet_count--;
    return packet;
}

static void clear_h264_packet_queue_locked(rtsp_h264_server_t *server)
{
    rtsp_h264_packet_t *packet = server->video_packet_head;
    server->video_packet_head = NULL;
    server->video_packet_tail = NULL;
    server->video_packet_count = 0;
    while (packet) {
        rtsp_h264_packet_t *next = packet->next;
        free_h264_packet(packet);
        packet = next;
    }
}

static void free_audio_packet(rtsp_audio_packet_t *packet)
{
    if (!packet) {
        return;
    }
    free(packet->data);
    free(packet);
}

static rtsp_audio_packet_t *pop_audio_packet_locked(rtsp_h264_server_t *server)
{
    rtsp_audio_packet_t *packet = server->audio_packet_head;
    if (!packet) {
        return NULL;
    }
    server->audio_packet_head = packet->next;
    if (!server->audio_packet_head) {
        server->audio_packet_tail = NULL;
    }
    packet->next = NULL;
    server->audio_packet_count--;
    return packet;
}

static void clear_audio_packet_queue_locked(rtsp_h264_server_t *server)
{
    rtsp_audio_packet_t *packet = server->audio_packet_head;
    server->audio_packet_head = NULL;
    server->audio_packet_tail = NULL;
    server->audio_packet_count = 0;
    while (packet) {
        rtsp_audio_packet_t *next = packet->next;
        free_audio_packet(packet);
        packet = next;
    }
}

/*
 * ============================
 * Socket 工具函数
 * ============================
 */

static void *video_rtp_sender_thread(void *arg);
static void *audio_rtp_sender_thread(void *arg);

static int set_reuseaddr(int fd)
{
    int yes = 1;
    return setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
}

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
 * ============================
 * Base64 编码
 * ============================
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
 * ============================
 * 地址/字符串工具
 * ============================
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
 * ============================
 * RTSP 头解析
 * ============================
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

static int parse_cseq(const char *request)
{
    const char *p = find_header_value(request, "CSeq");
    return p ? atoi(p) : 1;
}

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
 * parse_track_id
 * 从 SETUP 请求 URI 中解析 trackID 参数，例如 trackID=0 或 trackID=1。
 * 返回 0 或 1；无法解析时返回 -1。
 */
static int parse_track_id(const char *request)
{
    /* 查找请求行（第一行），从其中提取 URI */
    const char *line_end = strstr(request, "\r\n");
    if (!line_end) {
        line_end = strstr(request, "\n");
    }
    if (!line_end) {
        return -1;
    }

    /* 在请求行中查找 trackID= */
    const char *p = strstr(request, "trackID=");
    if (!p || p >= line_end) {
        /* 没有 trackID；某些播放器在 SETUP 时不带 trackID，
         * 默认视为 trackID=0 (视频) */
        return 0;
    }
    p += strlen("trackID=");
    if (p >= line_end) {
        return -1;
    }
    if (*p == '0') {
        return 0;
    }
    if (*p == '1') {
        return 1;
    }
    return -1;
}

/*
 * ============================
 * SDP 参数构建
 * ============================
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
                             sps[1], sps[2], sps[3]);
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
                 "%s,%s", sps_b64, pps_b64);
    }
}

/*
 * build_audio_config_hex
 * 将 AudioSpecificConfig 二进制转换为 SDP fmtp 需要的十六进制字符串。
 * 例如 {0x11, 0x88} → "1188"。
 */
static void build_audio_config_hex(rtsp_h264_server_t *server)
{
    size_t offset = 0;
    server->audio_config_hex[0] = '\0';
    for (size_t i = 0; i < server->audio_decoder_config_size; i++) {
        int written = snprintf(server->audio_config_hex + offset,
                               sizeof(server->audio_config_hex) - offset,
                               "%02x",
                               server->audio_decoder_config[i]);
        if (written < 0 || (size_t)written >= sizeof(server->audio_config_hex) - offset) {
            break;
        }
        offset += (size_t)written;
    }
}

/*
 * ============================
 * RTSP 响应发送
 * ============================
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
 * 生成双轨 SDP：trackID=0 为 H.264 视频，trackID=1 为 AAC 音频。
 */
static void send_describe_response(rtsp_h264_server_t *server, int fd, int cseq)
{
    char sdp[2048];
    char video_fmtp[512];
        char audio_fmtp[512];
    char local_ip[INET_ADDRSTRLEN];
    int offset;

    get_rtsp_local_ip(fd, local_ip, sizeof(local_ip));

    /* 视频 fmtp */
    if (server->sprop_parameter_sets[0]) {
        snprintf(video_fmtp,
                 sizeof(video_fmtp),
                 "a=fmtp:%d packetization-mode=1;profile-level-id=%s;sprop-parameter-sets=%s\r\n",
                 RTP_H264_PAYLOAD_TYPE,
                 server->profile_level_id,
                 server->sprop_parameter_sets);
    } else {
        snprintf(video_fmtp,
                 sizeof(video_fmtp),
                 "a=fmtp:%d packetization-mode=1;profile-level-id=%s\r\n",
                 RTP_H264_PAYLOAD_TYPE,
                 server->profile_level_id);
    }

    /* 构建 SDP 头部和视频轨 */
    offset = snprintf(sdp,
                      sizeof(sdp),
                      "v=0\r\n"
                      "o=- 0 0 IN IP4 %s\r\n"
                      "s=RK3566 Stream\r\n"
                      "c=IN IP4 %s\r\n"
                      "t=0 0\r\n"
                      "a=control:*\r\n",
                      local_ip,
                      local_ip);

    /* 视频 media 描述 */
    offset += snprintf(sdp + offset,
                       sizeof(sdp) - (size_t)offset,
                       "m=video 0 RTP/AVP %d\r\n"
                       "a=rtpmap:%d H264/90000\r\n"
                       "%s"
                       "a=control:trackID=0\r\n",
                       RTP_H264_PAYLOAD_TYPE,
                       RTP_H264_PAYLOAD_TYPE,
                       video_fmtp);

    /* 音频 media 描述 (如果启用) */
    if (server->audio_enabled && server->audio_decoder_config_size > 0) {
        const char *config_hex = server->audio_config_hex[0]
                                     ? server->audio_config_hex
                                     : "1188";
        uint32_t frame_len = server->audio_frame_length > 0
                                 ? server->audio_frame_length
                                 : 1024;

        snprintf(audio_fmtp,
                 sizeof(audio_fmtp),
                 "a=fmtp:%d streamtype=5;profile-level-id=1;"
                 "mode=AAC-hbr;config=%s;"
                 "sizeLength=13;indexLength=3;indexDeltaLength=3;"
                 "constantDuration=%u\r\n",
                 RTP_AAC_PAYLOAD_TYPE,
                 config_hex,
                 (unsigned int)frame_len);

        offset += snprintf(sdp + offset,
                           sizeof(sdp) - (size_t)offset,
                           "m=audio 0 RTP/AVP %d\r\n"
                           "a=rtpmap:%d MPEG4-GENERIC/%d/%d\r\n"
                           "%s"
                           "a=control:trackID=1\r\n",
                           RTP_AAC_PAYLOAD_TYPE,
                           RTP_AAC_PAYLOAD_TYPE,
                           server->audio_sample_rate > 0 ? server->audio_sample_rate : 48000,
                           server->audio_channels > 0 ? server->audio_channels : 1,
                           audio_fmtp);
    }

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
    LOG_INFO("rtsp: DESCRIBE dual-track SDP connection_ip=%s audio=%s\n",
             local_ip,
             server->audio_enabled ? "enabled" : "disabled");
}

/*
 * ============================
 * 客户端管理
 * ============================
 */

static void disconnect_client(rtsp_h264_server_t *server, rtsp_h264_client_t *client)
{
    int fd = -1;
    pthread_mutex_lock(&server->mutex);
    client->playing = 0;
    client->video_setup = 0;
    client->audio_setup = 0;
    client->video_rtp_addr_len = 0;
    client->video_rtcp_addr_len = 0;
    client->audio_rtp_addr_len = 0;
    client->audio_rtcp_addr_len = 0;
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
 * 根据 trackID 分别设置视频或音频 RTP 目标地址。
 */
static void handle_setup(rtsp_h264_server_t *server,
                         rtsp_h264_client_t *client,
                         const char *request,
                         int fd,
                         int cseq)
{
    int client_rtp_port = 0;
    int client_rtcp_port = 0;
    int track_id;

    if (parse_client_ports(request, &client_rtp_port, &client_rtcp_port) < 0) {
        LOG_ERROR("rtsp: SETUP missing client_port, session=%s\n", client->session_id);
        send_simple_response(fd, cseq, "Unsupported: missing client_port\r\n");
        return;
    }

    track_id = parse_track_id(request);
    if (track_id < 0 || track_id > 1) {
        LOG_ERROR("rtsp: SETUP invalid trackID, session=%s\n", client->session_id);
        send_simple_response(fd, cseq, "Unsupported: invalid trackID\r\n");
        return;
    }

    /* 如果请求音频轨但服务端未启用音频 */
    if (track_id == 1 && !server->audio_enabled) {
        LOG_ERROR("rtsp: SETUP audio track but audio not enabled, session=%s\n",
                  client->session_id);
        send_simple_response(fd, cseq, "Unsupported: audio not available\r\n");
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
    struct sockaddr_in rtcp_addr = peer;
    rtcp_addr.sin_port = htons((uint16_t)client_rtcp_port);

    /* 获取服务端对应轨道的 RTP/RTCP 端口 */
    int server_rtp_fd = (track_id == 0) ? server->video_rtp_fd : server->audio_rtp_fd;
    int server_rtcp_fd = (track_id == 0) ? server->video_rtcp_fd : server->audio_rtcp_fd;

    struct sockaddr_in local_rtp;
    struct sockaddr_in local_rtcp;
    socklen_t local_len = sizeof(local_rtp);
    uint16_t server_rtp_port = 0;
    uint16_t server_rtcp_port = 0;

    if (getsockname(server_rtp_fd, (struct sockaddr *)&local_rtp, &local_len) == 0) {
        server_rtp_port = ntohs(local_rtp.sin_port);
    }
    local_len = sizeof(local_rtcp);
    if (getsockname(server_rtcp_fd, (struct sockaddr *)&local_rtcp, &local_len) == 0) {
        server_rtcp_port = ntohs(local_rtcp.sin_port);
    }

    pthread_mutex_lock(&server->mutex);
    if (track_id == 0) {
        memset(&client->video_rtp_addr, 0, sizeof(client->video_rtp_addr));
        memcpy(&client->video_rtp_addr, &rtp_addr, sizeof(rtp_addr));
        client->video_rtp_addr_len = sizeof(rtp_addr);
        memset(&client->video_rtcp_addr, 0, sizeof(client->video_rtcp_addr));
        memcpy(&client->video_rtcp_addr, &rtcp_addr, sizeof(rtcp_addr));
        client->video_rtcp_addr_len = sizeof(rtcp_addr);
        client->video_setup = 1;
    } else {
        memset(&client->audio_rtp_addr, 0, sizeof(client->audio_rtp_addr));
        memcpy(&client->audio_rtp_addr, &rtp_addr, sizeof(rtp_addr));
        client->audio_rtp_addr_len = sizeof(rtp_addr);
        memset(&client->audio_rtcp_addr, 0, sizeof(client->audio_rtcp_addr));
        memcpy(&client->audio_rtcp_addr, &rtcp_addr, sizeof(rtcp_addr));
        client->audio_rtcp_addr_len = sizeof(rtcp_addr);
        client->audio_setup = 1;
    }
    pthread_mutex_unlock(&server->mutex);

    char peer_ip[INET_ADDRSTRLEN];
    sockaddr_to_ip_string((const struct sockaddr *)&peer, peer_ip, sizeof(peer_ip));
    LOG_INFO("rtsp: SETUP trackID=%d client_ip=%s client_port=%d-%d "
             "server_port=%u-%u session=%s\n",
             track_id,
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
 * send_play_response
 * 发送 PLAY 响应，包含 RTP-Info 头部，列出已 SETUP 的轨道和初始 seq/timestamp。
 */
static void send_play_response(rtsp_h264_server_t *server,
                               rtsp_h264_client_t *client,
                               int fd,
                               int cseq)
{
    char rtp_info[512];
    char local_ip[INET_ADDRSTRLEN];
    int has_video = client->video_setup && client->video_rtp_addr_len > 0;
    int has_audio = client->audio_setup && client->audio_rtp_addr_len > 0;

    get_rtsp_local_ip(fd, local_ip, sizeof(local_ip));
    rtp_info[0] = '\0';

    if (has_video) {
        char video_part[256];
        snprintf(video_part, sizeof(video_part),
                 "url=rtsp://%s:%d/%s/trackID=0;seq=%u;rtptime=%u",
                 local_ip,
                 server->port,
                 server->path,
                 (unsigned int)client->video_seq,
                 (unsigned int)server->video_timestamp);
        strncat(rtp_info, video_part, sizeof(rtp_info) - strlen(rtp_info) - 1);
    }

    if (has_audio) {
        char audio_part[256];
        if (rtp_info[0]) {
            strncat(rtp_info, ",", sizeof(rtp_info) - strlen(rtp_info) - 1);
        }
        snprintf(audio_part, sizeof(audio_part),
                 "url=rtsp://%s:%d/%s/trackID=1;seq=%u;rtptime=%u",
                 local_ip,
                 server->port,
                 server->path,
                 (unsigned int)client->audio_seq,
                 (unsigned int)server->audio_timestamp);
        strncat(rtp_info, audio_part, sizeof(rtp_info) - strlen(rtp_info) - 1);
    }

    char headers[640];
    snprintf(headers, sizeof(headers),
             "Session: %s\r\n"
             "%s%s\r\n",
             client->session_id,
             rtp_info[0] ? "RTP-Info: " : "",
             rtp_info[0] ? rtp_info : "");

    send_simple_response(fd, cseq, headers);
}

/*
 * handle_rtsp_request
 * 分发 OPTIONS/DESCRIBE/SETUP/PLAY/TEARDOWN。
 */
static void handle_rtsp_request(rtsp_h264_server_t *server,
                                rtsp_h264_client_t *client,
                                const char *request)
{
    int cseq = parse_cseq(request);
    int fd = client->fd;

    if (strncmp(request, "OPTIONS", 7) == 0) {
        LOG_INFO("rtsp: received OPTIONS cseq=%d session=%s\n", cseq, client->session_id);
        send_simple_response(fd, cseq,
                             "Public: OPTIONS, DESCRIBE, SETUP, PLAY, TEARDOWN\r\n");
    } else if (strncmp(request, "DESCRIBE", 8) == 0) {
        LOG_INFO("rtsp: received DESCRIBE cseq=%d session=%s\n", cseq, client->session_id);
        send_describe_response(server, fd, cseq);
    } else if (strncmp(request, "SETUP", 5) == 0) {
        LOG_INFO("rtsp: received SETUP cseq=%d session=%s\n", cseq, client->session_id);
        handle_setup(server, client, request, fd, cseq);
    } else if (strncmp(request, "PLAY", 4) == 0) {
        int should_play = 0;
        pthread_mutex_lock(&server->mutex);
        should_play = (client->video_setup && client->video_rtp_addr_len > 0) ||
                      (client->audio_setup && client->audio_rtp_addr_len > 0);
        client->playing = should_play;
        pthread_mutex_unlock(&server->mutex);

        LOG_INFO("rtsp: received PLAY cseq=%d session=%s playing=%d request_idr=%d\n",
                 cseq,
                 client->session_id,
                 should_play,
                 should_play && server->request_idr ? 1 : 0);

        if (should_play && server->request_idr) {
            server->request_idr(server->request_idr_opaque);
        }

        send_play_response(server, client, fd, cseq);
    } else if (strncmp(request, "TEARDOWN", 8) == 0) {
        char headers[128];
        LOG_INFO("rtsp: received TEARDOWN cseq=%d session=%s\n", cseq, client->session_id);
        snprintf(headers, sizeof(headers), "Session: %s\r\n", client->session_id);
        send_simple_response(fd, cseq, headers);
        disconnect_client(server, client);
    } else {
        send_simple_response(fd, cseq, "");
    }
}

/*
 * ============================
 * 客户端线程管理
 * ============================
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

static void *rtsp_client_thread(void *arg)
{
    rtsp_client_thread_arg_t *thread_arg = (rtsp_client_thread_arg_t *)arg;
    rtsp_h264_server_t *server = thread_arg->server;
    rtsp_h264_client_t *client = thread_arg->client;
    int fd = client->fd;

    free(thread_arg);

    LOG_INFO("rtsp: client connected, session=%s\n", client->session_id);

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

    LOG_INFO("rtsp: client disconnected, session=%s\n", client->session_id);
    disconnect_client(server, client);
    return NULL;
}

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
            client->video_seq = 1;
            client->audio_seq = 1;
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

static void release_reserved_client(rtsp_h264_server_t *server, rtsp_h264_client_t *client)
{
    pthread_mutex_lock(&server->mutex);
    client->active = 0;
    client->playing = 0;
    client->thread_started = 0;
    client->video_rtp_addr_len = 0;
    client->video_rtcp_addr_len = 0;
    client->audio_rtp_addr_len = 0;
    client->audio_rtcp_addr_len = 0;
    client->fd = -1;
    pthread_mutex_unlock(&server->mutex);
}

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
                    LOG_WARN("rtsp: too many clients, reject new connection\n");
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
 * ============================
 * RTCP Sender Report
 * ============================
 */

/*
 * send_rtcp_sr
 * 为指定轨道发送一个复合 RTCP 包 (SR + SDES CNAME)。
 *
 * 参数:
 *   fd             发送 socket。
 *   addr            目标地址。
 *   addr_len        目标地址长度。
 *   ssrc            本轨道 SSRC。
 *   rtp_timestamp   当前 RTP 时间戳。
 *   packet_count    累计 RTP 包数。
 *   octet_count     累计 RTP 字节数。
 *   cname           CNAME 字符串。
 */
static int send_rtcp_sr(int fd,
                        const struct sockaddr *addr,
                        socklen_t addr_len,
                        uint32_t ssrc,
                        uint32_t rtp_timestamp,
                        uint32_t packet_count,
                        uint32_t octet_count,
                        const char *cname)
{
    enum {
        RTCP_SR_SIZE = 28,
        RTCP_SR_PACKET_TYPE = 200,
        RTCP_SDES_PACKET_TYPE = 202,
        RTCP_SDES_CNAME = 1,
    };
    uint8_t buffer[256];
    struct timespec now;
    size_t cname_len = cname ? strlen(cname) : 0;
    const size_t sdes_start = RTCP_SR_SIZE;
    size_t offset;
    uint32_t ntp_seconds;
    uint32_t ntp_fraction;

    if (fd < 0 || !addr || addr_len == 0) {
        errno = EINVAL;
        return -1;
    }
    if (cname_len > 63) {
        cname_len = 63;
    }
    if (clock_gettime(CLOCK_REALTIME, &now) != 0) {
        return -1;
    }

    ntp_seconds = (uint32_t)((uint64_t)now.tv_sec + NTP_DELTA);
    ntp_fraction = (uint32_t)(((uint64_t)now.tv_nsec << 32) /
                              1000000000ULL);

    /* Sender Report: V=2, P=0, RC=0, length=6，共 28 字节。 */
    buffer[0] = 0x80;
    buffer[1] = RTCP_SR_PACKET_TYPE;
    write_u16_be(buffer + 2, 6);
    write_u32_be(buffer + 4, ssrc);
    write_u32_be(buffer + 8, ntp_seconds);
    write_u32_be(buffer + 12, ntp_fraction);
    write_u32_be(buffer + 16, rtp_timestamp);
    write_u32_be(buffer + 20, packet_count);
    write_u32_be(buffer + 24, octet_count);

    /* 独立 SDES 包：V=2, SC=1，包含一个 CNAME chunk。 */
    buffer[sdes_start] = 0x81;
    buffer[sdes_start + 1] = RTCP_SDES_PACKET_TYPE;
    offset = sdes_start + 4;
    write_u32_be(buffer + offset, ssrc);
    offset += 4;
    buffer[offset++] = RTCP_SDES_CNAME;
    buffer[offset++] = (uint8_t)cname_len;
    if (cname_len > 0) {
        memcpy(buffer + offset, cname, cname_len);
        offset += cname_len;
    }
    buffer[offset++] = 0;
    while ((offset - sdes_start) & 3U) {
        buffer[offset++] = 0;
    }
    write_u16_be(buffer + sdes_start + 2,
                 (uint16_t)(((offset - sdes_start) / 4) - 1));

    ssize_t sent = sendto(fd, buffer, offset, 0, addr, addr_len);
    if (sent < 0) {
        return -1;
    }
    if ((size_t)sent != offset) {
        errno = EIO;
        return -1;
    }
    return 0;
}

/*
 * ============================
 * 视频 RTP 发包
 * ============================
 */

static int has_playing_client_locked(rtsp_h264_server_t *server)
{
    for (int i = 0; i < RTSP_H264_MAX_CLIENTS; i++) {
        rtsp_h264_client_t *client = &server->clients[i];
        if (client->active && client->playing && client->video_rtp_addr_len > 0) {
            return 1;
        }
    }
    return 0;
}

static int has_playing_audio_client_locked(rtsp_h264_server_t *server)
{
    for (int i = 0; i < RTSP_H264_MAX_CLIENTS; i++) {
        rtsp_h264_client_t *client = &server->clients[i];
        if (client->active && client->playing && client->audio_rtp_addr_len > 0) {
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

static uint32_t rtp_timestamp_step(const rtsp_h264_server_t *server)
{
    int fps = server->fps > 0 ? server->fps : 30;
    return (uint32_t)(90000 / fps);
}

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
 * 组装 RTP 头并发送给一个客户端；使用指定 socket 和 payload type。
 */
static int send_rtp_packet_to_client_internal(
    int rtp_fd,
    rtsp_h264_client_t *client,
    const uint8_t *payload,
    size_t payload_size,
    uint32_t timestamp,
    uint32_t ssrc,
    int marker,
    uint8_t payload_type_base,
    uint16_t *seq_ptr,
    unsigned long *packets_sent_ptr,
    unsigned long *octets_sent_ptr,
    unsigned long *server_packets_sent_ptr,
    h264_frame_send_stats_t *stats)
{
    uint8_t packet[RTP_MAX_PACKET_SIZE];
    uint16_t seq = *seq_ptr;
    uint8_t pt = (uint8_t)((marker ? 0x80 : 0x00) | (payload_type_base & 0x7f));

    if (payload_size > RTP_MAX_PAYLOAD_SIZE) {
        return -1;
    }

    packet[0] = 0x80;
    packet[1] = pt;
    packet[2] = (uint8_t)(seq >> 8);
    packet[3] = (uint8_t)(seq & 0xff);
    packet[4] = (uint8_t)(timestamp >> 24);
    packet[5] = (uint8_t)(timestamp >> 16);
    packet[6] = (uint8_t)(timestamp >> 8);
    packet[7] = (uint8_t)(timestamp & 0xff);
    packet[8] = (uint8_t)(ssrc >> 24);
    packet[9] = (uint8_t)(ssrc >> 16);
    packet[10] = (uint8_t)(ssrc >> 8);
    packet[11] = (uint8_t)(ssrc & 0xff);

    memcpy(packet + RTP_HEADER_SIZE, payload, payload_size);

    /* 根据 track 选择 socket 和目标地址 */
    struct sockaddr_storage *dst_addr;
    socklen_t dst_len;
    if (payload_type_base == RTP_H264_PAYLOAD_TYPE) {
        dst_addr = &client->video_rtp_addr;
        dst_len = client->video_rtp_addr_len;
    } else {
        dst_addr = &client->audio_rtp_addr;
        dst_len = client->audio_rtp_addr_len;
    }

    ssize_t sent = sendto(rtp_fd,
                          packet,
                          RTP_HEADER_SIZE + payload_size,
                          0,
                          (const struct sockaddr *)dst_addr,
                          dst_len);
    if (sent < 0) {
        return -1;
    }
    if ((size_t)sent != RTP_HEADER_SIZE + payload_size) {
        errno = EIO;
        return -1;
    }

    LOG_DEBUG("rtp: packet session=%s seq=%u timestamp=%u marker=%d pt=%u "
              "payload=%zu\n",
              client->session_id,
              (unsigned int)seq,
              (unsigned int)timestamp,
              marker ? 1 : 0,
              (unsigned int)payload_type_base,
              payload_size);

    if (stats) {
        record_frame_seq(stats, client, seq);
    }

    (*seq_ptr)++;
    (*packets_sent_ptr)++;
    if (octets_sent_ptr) {
        *octets_sent_ptr += (unsigned long)payload_size;
    }
    if (server_packets_sent_ptr) {
        (*server_packets_sent_ptr)++;
    }
    return 0;
}

/*
 * send_video_rtp_packet_locked
 * 在持有锁时把视频 RTP payload 分发给所有视频轨 PLAY 的客户端。
 */
static int send_video_rtp_packet_locked(rtsp_h264_server_t *server,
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
        if (!client->active || !client->playing || client->video_rtp_addr_len == 0) {
            continue;
        }
        if (send_rtp_packet_to_client_internal(
                server->video_rtp_fd,
                client,
                payload,
                payload_size,
                timestamp,
                server->video_ssrc,
                marker,
                RTP_H264_PAYLOAD_TYPE,
                &client->video_seq,
                &client->video_rtp_packets_sent,
                &client->video_rtp_octets_sent,
                &server->video_rtp_packets_sent,
                stats) < 0) {
            LOG_ERROR("rtp: video sendto failed session=%s errno=%d\n",
                     client->session_id, errno);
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

static int send_video_rtp_packet_from_sender(rtsp_h264_server_t *server,
                                             const uint8_t *payload,
                                             size_t payload_size,
                                             uint32_t timestamp,
                                             int marker,
                                             h264_frame_send_stats_t *stats)
{
    int ret = -1;
    pthread_mutex_lock(&server->mutex);
    if (server->running && server->video_rtp_fd >= 0 && has_playing_client_locked(server)) {
        ret = send_video_rtp_packet_locked(server, payload, payload_size,
                                            timestamp, marker, stats);
    }
    pthread_mutex_unlock(&server->mutex);
    return ret;
}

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

    if (stats) {
        stats->nal_count++;
        if (nal_type == 5) {
            stats->sent_idr = 1;
        }
    }

    if (nal_size <= RTP_MAX_PAYLOAD_SIZE) {
        return send_video_rtp_packet_from_sender(server, nal, nal_size,
                                                  timestamp, marker, stats);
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
        if (send_video_rtp_packet_from_sender(server, fu_payload, chunk + 2,
                                               timestamp, end && marker,
                                               stats) < 0) {
            return -1;
        }
        offset += chunk;
    }
    return 0;
}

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
 * 视频 RTP 时间戳优先使用 packet 中携带的 PTS，否则按帧率递增。
 */
static int send_h264_packet_from_sender(rtsp_h264_server_t *server,
                                        const uint8_t *data,
                                        size_t size)
{
    if (!server || !data || size == 0) {
        return -1;
    }

    pthread_mutex_lock(&server->mutex);
    int can_send = server->running && server->video_rtp_fd >= 0 &&
                   has_playing_client_locked(server);
    pthread_mutex_unlock(&server->mutex);
    if (!can_send) {
        return 0;
    }

    const uint8_t *end = data + size;
    const uint8_t *p = data;
    int sent_any = 0;
    uint32_t frame_timestamp = server->video_timestamp;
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
                int ret = send_h264_nal_from_sender(server, data, size,
                                                     frame_timestamp, 1, &stats);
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
            int ret = send_h264_nal_from_sender(server, nal,
                                                 (size_t)(nal_end - nal),
                                                 frame_timestamp, marker, &stats);
            if (ret == 0 || stats.rtp_packets > before_packets) {
                sent_any = 1;
            }
        }
        p = nal_end;
    }

    if (sent_any) {
        uint32_t ts_step = rtp_timestamp_step(server);
        server->h264_frames_sent++;
        server->video_timestamp += ts_step;
    }

    return 0;
}

/*
 * ============================
 * 视频 RTP Sender 线程
 * ============================
 */

static void *video_rtp_sender_thread(void *arg)
{
    rtsp_h264_server_t *server = (rtsp_h264_server_t *)arg;
    unsigned long thread_id = (unsigned long)pthread_self();
    int64_t last_rtcp_us = 0;

    LOG_INFO("rtp: video sender thread started thread=%lu\n", thread_id);

    while (1) {
        rtsp_h264_packet_t *packet = NULL;

        pthread_mutex_lock(&server->mutex);
        while (server->running && !server->video_packet_head) {
            pthread_cond_wait(&server->video_packet_cond, &server->mutex);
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

        /* Periodic RTCP SR */
        {
            int64_t now_us = (int64_t)(monotonic_seconds() * 1000000.0);
            if (last_rtcp_us == 0 || now_us - last_rtcp_us >= RTCP_SR_INTERVAL_US) {
                int sent_rtcp = 0;
                pthread_mutex_lock(&server->mutex);
                if (server->running && server->video_rtcp_fd >= 0 &&
                    has_playing_client_locked(server)) {
                    for (int i = 0; i < RTSP_H264_MAX_CLIENTS; i++) {
                        rtsp_h264_client_t *client = &server->clients[i];
                        if (!client->active || !client->playing ||
                            client->video_rtcp_addr_len == 0) {
                            continue;
                        }
                        if (send_rtcp_sr(
                                server->video_rtcp_fd,
                                (const struct sockaddr *)&client->video_rtcp_addr,
                                client->video_rtcp_addr_len,
                                server->video_ssrc,
                                server->video_timestamp,
                                (uint32_t)client->video_rtp_packets_sent,
                                (uint32_t)client->video_rtp_octets_sent,
                                server->rtcp_cname) < 0) {
                            LOG_WARN("rtcp: video SR sendto failed session=%s "
                                     "errno=%d\n",
                                     client->session_id, errno);
                        } else {
                            sent_rtcp = 1;
                        }
                    }
                }
                pthread_mutex_unlock(&server->mutex);
                if (sent_rtcp) {
                    last_rtcp_us = now_us;
                }
            }
        }
    }

    LOG_INFO("rtp: video sender thread stopped thread=%lu\n", thread_id);
    return NULL;
}

/*
 * ============================
 * 音频 AAC/RTP 封包 (RFC 3640)
 * ============================
 */

/*
 * build_aac_rtp_payload
 * 在 buffer 中构建 AAC RTP payload (AU-header + raw AAC)。
 * 返回 payload 总字节数；失败返回 0。
 *
 * payload format:
 *   [0..1] = AU-headers-length (16 bits, fixed 0x0010)
 *   [2..3] = 13-bit AU-size + 3-bit AU-Index (0)
 *   [4..]  = AAC raw data
 */
static size_t build_aac_rtp_payload(uint8_t *buffer, size_t buffer_size,
                                    const uint8_t *aac_data, size_t aac_size)
{
    size_t total = AAC_AU_HEADER_SIZE + aac_size;

    if (total > buffer_size) {
        return 0;
    }

    /* AU-headers-length = 16 bits */
    buffer[0] = 0x00;
    buffer[1] = 0x10;

    /* 13-bit AU-size + 3-bit AU-Index (0) */
    buffer[2] = (uint8_t)((aac_size >> 5) & 0xff);
    buffer[3] = (uint8_t)((aac_size & 0x1f) << 3);

    memcpy(buffer + AAC_AU_HEADER_SIZE, aac_data, aac_size);
    return total;
}

/*
 * send_audio_rtp_packet_locked
 * 在持有锁时把 AAC RTP payload 分发给所有音频轨 PLAY 的客户端。
 */
static int send_audio_rtp_packet_locked(rtsp_h264_server_t *server,
                                        const uint8_t *aac_data,
                                        size_t aac_size,
                                        uint32_t timestamp)
{
    uint8_t payload[RTP_MAX_PAYLOAD_SIZE];
    size_t payload_size;
    int sent_any = 0;

    /* 如果单个 AAC 帧超过 RTP payload 限制则需要分片，但 64kbps AAC 通常不会。
     * 实现分片保护：如果帧太大，记录错误并跳过。 */
    if (AAC_AU_HEADER_SIZE + aac_size > RTP_MAX_PAYLOAD_SIZE) {
        LOG_ERROR("rtp: audio AAC frame too large for single RTP packet: "
                  "aac=%zu max_payload=%d\n",
                  aac_size, RTP_MAX_PAYLOAD_SIZE);
        /* 尝试分片发送 (RFC 3640 fragmentation)
         * 简化处理：对于超过限制的帧，直接丢弃。 */
        return -1;
    }

    payload_size = build_aac_rtp_payload(payload, sizeof(payload),
                                         aac_data, aac_size);
    if (payload_size == 0) {
        return -1;
    }

    for (int i = 0; i < RTSP_H264_MAX_CLIENTS; i++) {
        rtsp_h264_client_t *client = &server->clients[i];
        if (!client->active || !client->playing || client->audio_rtp_addr_len == 0) {
            continue;
        }

        uint8_t packet[RTP_MAX_PACKET_SIZE];
        uint16_t seq = client->audio_seq;
        /* Marker=1: 每个 AAC 帧是完整的 access unit */
        uint8_t pt = (uint8_t)(0x80 | RTP_AAC_PAYLOAD_TYPE);

        packet[0] = 0x80;
        packet[1] = pt;
        packet[2] = (uint8_t)(seq >> 8);
        packet[3] = (uint8_t)(seq & 0xff);
        packet[4] = (uint8_t)(timestamp >> 24);
        packet[5] = (uint8_t)(timestamp >> 16);
        packet[6] = (uint8_t)(timestamp >> 8);
        packet[7] = (uint8_t)(timestamp & 0xff);
        packet[8] = (uint8_t)(server->audio_ssrc >> 24);
        packet[9] = (uint8_t)(server->audio_ssrc >> 16);
        packet[10] = (uint8_t)(server->audio_ssrc >> 8);
        packet[11] = (uint8_t)(server->audio_ssrc & 0xff);

        memcpy(packet + RTP_HEADER_SIZE, payload, payload_size);

        ssize_t sent = sendto(server->audio_rtp_fd,
                              packet,
                              RTP_HEADER_SIZE + payload_size,
                              0,
                              (const struct sockaddr *)&client->audio_rtp_addr,
                              client->audio_rtp_addr_len);
        if (sent < 0) {
            LOG_ERROR("rtp: audio sendto failed session=%s errno=%d\n",
                     client->session_id, errno);
            continue;
        }
        if ((size_t)sent != RTP_HEADER_SIZE + payload_size) {
            continue;
        }

        client->audio_seq++;
        client->audio_rtp_packets_sent++;
        client->audio_rtp_octets_sent += (unsigned long)payload_size;
        server->audio_rtp_packets_sent++;
        server->audio_rtp_bytes_sent += (unsigned long)(RTP_HEADER_SIZE + payload_size);
        sent_any = 1;
    }

    return sent_any ? 0 : -1;
}

/*
 * ============================
 * 音频 RTP Sender 线程
 * ============================
 */

static void *audio_rtp_sender_thread(void *arg)
{
    rtsp_h264_server_t *server = (rtsp_h264_server_t *)arg;
    unsigned long thread_id = (unsigned long)pthread_self();
    int64_t last_rtcp_us = 0;

    LOG_INFO("rtp: audio sender thread started thread=%lu\n", thread_id);

    while (1) {
        rtsp_audio_packet_t *packet = NULL;

        pthread_mutex_lock(&server->mutex);
        while (server->running && !server->audio_packet_head) {
            pthread_cond_wait(&server->audio_packet_cond, &server->mutex);
        }
        if (!server->running) {
            pthread_mutex_unlock(&server->mutex);
            break;
        }
        packet = pop_audio_packet_locked(server);
        pthread_mutex_unlock(&server->mutex);

        if (packet) {
            /* 使用 PTS 计算 RTP 时间戳 */
            uint32_t audio_ts;
            pthread_mutex_lock(&server->mutex);
            if (server->audio_timestamp_base_us == 0 && packet->pts_us > 0) {
                /* 首包保留随机起始 RTP 时间戳，只建立 PTS 基准。 */
                server->audio_timestamp_base_us = packet->pts_us;
                server->audio_timestamp_base_rtp = server->audio_timestamp;
            } else if (packet->pts_us > 0 && server->audio_timestamp_base_us > 0) {
                int64_t pts_delta_us = packet->pts_us - server->audio_timestamp_base_us;
                if (pts_delta_us >= 0) {
                    uint64_t timestamp_delta =
                        (uint64_t)pts_delta_us *
                        (uint64_t)server->audio_sample_rate / 1000000ULL;
                    server->audio_timestamp =
                        server->audio_timestamp_base_rtp +
                        (uint32_t)timestamp_delta;
                } else {
                    /* 采集时钟回跳时重建基准，保证 RTP 时间戳连续。 */
                    server->audio_timestamp += server->audio_frame_length;
                    server->audio_timestamp_base_us = packet->pts_us;
                    server->audio_timestamp_base_rtp = server->audio_timestamp;
                }
            } else {
                /* 没有有效 PTS 时按帧长递增 */
                uint32_t frame_len = server->audio_frame_length > 0
                                         ? server->audio_frame_length : 1024;
                server->audio_timestamp += frame_len;
            }
            audio_ts = server->audio_timestamp;

            int can_send = server->running && server->audio_rtp_fd >= 0 &&
                           has_playing_audio_client_locked(server);
            pthread_mutex_unlock(&server->mutex);

            if (can_send) {
                pthread_mutex_lock(&server->mutex);
                send_audio_rtp_packet_locked(server, packet->data, packet->size, audio_ts);
                pthread_mutex_unlock(&server->mutex);
            }

            free_audio_packet(packet);
        }

        /* Periodic RTCP SR for audio */
        {
            int64_t now_us = (int64_t)(monotonic_seconds() * 1000000.0);
            if (last_rtcp_us == 0 || now_us - last_rtcp_us >= RTCP_SR_INTERVAL_US) {
                int sent_rtcp = 0;
                pthread_mutex_lock(&server->mutex);
                if (server->running && server->audio_rtcp_fd >= 0 &&
                    has_playing_audio_client_locked(server)) {
                    for (int i = 0; i < RTSP_H264_MAX_CLIENTS; i++) {
                        rtsp_h264_client_t *client = &server->clients[i];
                        if (!client->active || !client->playing ||
                            client->audio_rtcp_addr_len == 0) {
                            continue;
                        }
                        if (send_rtcp_sr(
                                server->audio_rtcp_fd,
                                (const struct sockaddr *)&client->audio_rtcp_addr,
                                client->audio_rtcp_addr_len,
                                server->audio_ssrc,
                                server->audio_timestamp,
                                (uint32_t)client->audio_rtp_packets_sent,
                                (uint32_t)client->audio_rtp_octets_sent,
                                server->rtcp_cname) < 0) {
                            LOG_WARN("rtcp: audio SR sendto failed session=%s "
                                     "errno=%d\n",
                                     client->session_id, errno);
                        } else {
                            sent_rtcp = 1;
                        }
                    }
                }
                pthread_mutex_unlock(&server->mutex);
                if (sent_rtcp) {
                    last_rtcp_us = now_us;
                }
            }
        }
    }

    LOG_INFO("rtp: audio sender thread stopped thread=%lu\n", thread_id);
    return NULL;
}

/*
 * ============================
 * 公开 API
 * ============================
 */

int rtsp_h264_server_init(rtsp_h264_server_t *server,
                          const rtsp_h264_server_config_t *cfg)
{
    if (!server || !cfg) {
        return -1;
    }

    memset(server, 0, sizeof(*server));
    server->listen_fd = -1;
    server->video_rtp_fd = -1;
    server->video_rtcp_fd = -1;
    server->audio_rtp_fd = -1;
    server->audio_rtcp_fd = -1;
    server->port = cfg->port > 0 ? cfg->port : 8554;
    server->fps = cfg->fps > 0 ? cfg->fps : 30;

    /* 视频 SSRC 和时间戳 */
    server->video_timestamp = 0x12345678u;
    server->video_ssrc = 0x13572468u;

    /* 音频 SSRC: 与视频不同，使播放器区分两个轨道 */
    server->audio_timestamp = 0x9abcdef0u;
    server->audio_timestamp_base_rtp = server->audio_timestamp;
    server->audio_ssrc = 0x24683579u;

    /* 共用 CNAME，播放器通过它关联两个 SSRC */
    snprintf(server->rtcp_cname, sizeof(server->rtcp_cname),
             "rk3566@rtsp");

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

    /* 音频参数 */
    server->audio_enabled = cfg->audio_enabled;
    if (cfg->audio_enabled) {
        server->audio_sample_rate = cfg->audio_sample_rate > 0
                                        ? cfg->audio_sample_rate : 48000;
        server->audio_channels = cfg->audio_channels > 0
                                     ? cfg->audio_channels : 1;
        server->audio_frame_length = cfg->audio_frame_length > 0
                                         ? cfg->audio_frame_length : 1024;
        if (cfg->audio_decoder_config && cfg->audio_decoder_config_size > 0 &&
            cfg->audio_decoder_config_size <= sizeof(server->audio_decoder_config)) {
            memcpy(server->audio_decoder_config,
                   cfg->audio_decoder_config,
                   cfg->audio_decoder_config_size);
            server->audio_decoder_config_size = cfg->audio_decoder_config_size;
        }
        build_audio_config_hex(server);
    }

    build_sdp_params(server, cfg->extra_data, cfg->extra_data_size);

    if (pthread_mutex_init(&server->mutex, NULL) != 0) {
        perror("rtsp pthread_mutex_init");
        return -1;
    }
    server->mutex_initialized = 1;

    if (pthread_cond_init(&server->video_packet_cond, NULL) != 0) {
        perror("rtsp pthread_cond_init video");
        rtsp_h264_server_deinit(server);
        return -1;
    }
    server->video_packet_cond_initialized = 1;

    if (pthread_cond_init(&server->audio_packet_cond, NULL) != 0) {
        perror("rtsp pthread_cond_init audio");
        rtsp_h264_server_deinit(server);
        return -1;
    }
    server->audio_packet_cond_initialized = 1;

    server->video_packet_capacity = H264_PACKET_QUEUE_CAPACITY;
    server->audio_packet_capacity = RTSP_AUDIO_QUEUE_CAPACITY;

    server->listen_fd = make_tcp_server_socket(server->port);
    if (server->listen_fd < 0) {
        rtsp_h264_server_deinit(server);
        return -1;
    }

    /* 创建四路 UDP socket: 视频 RTP/RTCP + 音频 RTP/RTCP */
    {
        uint16_t video_rtp_port = 0, video_rtcp_port = 0;
        uint16_t audio_rtp_port = 0, audio_rtcp_port = 0;

        server->video_rtp_fd = make_udp_socket(&video_rtp_port);
        server->video_rtcp_fd = make_udp_socket(&video_rtcp_port);
        if (server->audio_enabled) {
            server->audio_rtp_fd = make_udp_socket(&audio_rtp_port);
            server->audio_rtcp_fd = make_udp_socket(&audio_rtcp_port);
        }

        if (server->video_rtp_fd < 0 || server->video_rtcp_fd < 0 ||
            (server->audio_enabled &&
             (server->audio_rtp_fd < 0 || server->audio_rtcp_fd < 0))) {
            rtsp_h264_server_deinit(server);
            return -1;
        }

        LOG_INFO("rtsp: video RTP/RTCP ports %u-%u\n",
                 video_rtp_port, video_rtcp_port);
        if (server->audio_enabled) {
            LOG_INFO("rtsp: audio RTP/RTCP ports %u-%u\n",
                     audio_rtp_port, audio_rtcp_port);
        }
    }

    server->running = 1;

    /* 启动视频 RTP sender 线程 */
    if (pthread_create(&server->video_rtp_thread, NULL,
                       video_rtp_sender_thread, server) != 0) {
        perror("rtp video sender pthread_create");
        rtsp_h264_server_deinit(server);
        return -1;
    }
    server->video_rtp_thread_started = 1;

    /* 启动音频 RTP sender 线程 (如果启用) */
    if (server->audio_enabled) {
        if (pthread_create(&server->audio_rtp_thread, NULL,
                           audio_rtp_sender_thread, server) != 0) {
            perror("rtp audio sender pthread_create");
            rtsp_h264_server_deinit(server);
            return -1;
        }
        server->audio_rtp_thread_started = 1;
    }

    /* 启动 RTSP accept 线程 */
    if (pthread_create(&server->thread, NULL, rtsp_thread, server) != 0) {
        perror("rtsp pthread_create");
        rtsp_h264_server_deinit(server);
        return -1;
    }
    server->thread_started = 1;

    LOG_INFO("rtsp: listening on rtsp://0.0.0.0:%d/%s "
             "(dual-track, max_clients=%d, audio=%s)\n",
             server->port, server->path,
             RTSP_H264_MAX_CLIENTS,
             server->audio_enabled ? "enabled" : "disabled");

    return 0;
}

void rtsp_h264_server_deinit(rtsp_h264_server_t *server)
{
    if (!server) {
        return;
    }

    if (server->mutex_initialized) {
        pthread_mutex_lock(&server->mutex);
        server->running = 0;
        clear_h264_packet_queue_locked(server);
        clear_audio_packet_queue_locked(server);
        if (server->video_packet_cond_initialized) {
            pthread_cond_broadcast(&server->video_packet_cond);
        }
        if (server->audio_packet_cond_initialized) {
            pthread_cond_broadcast(&server->audio_packet_cond);
        }
        pthread_mutex_unlock(&server->mutex);
    } else {
        server->running = 0;
    }

    /* Join 视频 RTP sender */
    if (server->video_rtp_thread_started) {
        pthread_join(server->video_rtp_thread, NULL);
        server->video_rtp_thread_started = 0;
    }

    /* Join 音频 RTP sender */
    if (server->audio_rtp_thread_started) {
        pthread_join(server->audio_rtp_thread, NULL);
        server->audio_rtp_thread_started = 0;
    }

    /* Join RTSP accept 线程 */
    if (server->thread_started) {
        pthread_join(server->thread, NULL);
        server->thread_started = 0;
    }

    /* 关闭所有客户端 */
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

    /* 关闭所有 socket */
    if (server->listen_fd >= 0) {
        close(server->listen_fd);
        server->listen_fd = -1;
    }
    if (server->video_rtp_fd >= 0) {
        close(server->video_rtp_fd);
        server->video_rtp_fd = -1;
    }
    if (server->video_rtcp_fd >= 0) {
        close(server->video_rtcp_fd);
        server->video_rtcp_fd = -1;
    }
    if (server->audio_rtp_fd >= 0) {
        close(server->audio_rtp_fd);
        server->audio_rtp_fd = -1;
    }
    if (server->audio_rtcp_fd >= 0) {
        close(server->audio_rtcp_fd);
        server->audio_rtcp_fd = -1;
    }

    if (server->video_packet_cond_initialized) {
        pthread_cond_destroy(&server->video_packet_cond);
        server->video_packet_cond_initialized = 0;
    }
    if (server->audio_packet_cond_initialized) {
        pthread_cond_destroy(&server->audio_packet_cond);
        server->audio_packet_cond_initialized = 0;
    }
    if (server->mutex_initialized) {
        pthread_mutex_destroy(&server->mutex);
        server->mutex_initialized = 0;
    }
}

/*
 * rtsp_h264_server_send_h264
 * 深拷贝 H.264 packet 入队；视频 RTP sender 线程负责拆包和发包。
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
    if (!server->running || server->video_rtp_fd < 0 ||
        !has_playing_client_locked(server)) {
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
    if (!server->running || server->video_rtp_fd < 0 ||
        !has_playing_client_locked(server)) {
        pthread_mutex_unlock(&server->mutex);
        free_h264_packet(packet);
        return 0;
    }

    while (server->video_packet_count >= server->video_packet_capacity) {
        rtsp_h264_packet_t *old = pop_h264_packet_locked(server);
        if (!old) {
            break;
        }
        server->h264_packets_dropped++;
        LOG_WARN("rtp: h264 packet_queue full, dropped_oldest size=%zu "
                 "dropped=%lu queued=%d\n",
                 old->size, server->h264_packets_dropped,
                 server->video_packet_count);
        free_h264_packet(old);
    }

    if (server->video_packet_tail) {
        server->video_packet_tail->next = packet;
    } else {
        server->video_packet_head = packet;
    }
    server->video_packet_tail = packet;
    server->video_packet_count++;

    pthread_cond_signal(&server->video_packet_cond);
    pthread_mutex_unlock(&server->mutex);
    return 0;
}

/*
 * rtsp_h264_server_send_audio
 * 深拷贝 AAC packet 入队；音频 RTP sender 线程负责封包和发包。
 * 队列满时丢弃最旧包，避免延迟累积。
 */
int rtsp_h264_server_send_audio(rtsp_h264_server_t *server,
                                const uint8_t *data,
                                size_t size,
                                int64_t pts_us)
{
    rtsp_audio_packet_t *packet = NULL;

    if (!server || !data || size == 0) {
        return -1;
    }
    if (!server->audio_enabled) {
        return 0;
    }

    pthread_mutex_lock(&server->mutex);
    if (!server->running || server->audio_rtp_fd < 0) {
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
    packet->pts_us = pts_us;

    pthread_mutex_lock(&server->mutex);
    if (!server->running || server->audio_rtp_fd < 0) {
        pthread_mutex_unlock(&server->mutex);
        free_audio_packet(packet);
        return 0;
    }

    /* 队列满时丢弃最旧包，避免延迟累积 */
    while (server->audio_packet_count >= server->audio_packet_capacity) {
        rtsp_audio_packet_t *old = pop_audio_packet_locked(server);
        if (!old) {
            break;
        }
        server->audio_packets_dropped++;
        LOG_WARN("rtp: audio packet_queue full, dropped_oldest size=%zu "
                 "dropped=%lu queued=%d\n",
                 old->size, server->audio_packets_dropped,
                 server->audio_packet_count);
        free_audio_packet(old);
    }

    if (server->audio_packet_tail) {
        server->audio_packet_tail->next = packet;
    } else {
        server->audio_packet_head = packet;
    }
    server->audio_packet_tail = packet;
    server->audio_packet_count++;

    pthread_cond_signal(&server->audio_packet_cond);
    pthread_mutex_unlock(&server->mutex);
    return 0;
}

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

int rtsp_h264_server_has_audio_client(rtsp_h264_server_t *server)
{
    int playing = 0;
    if (!server) {
        return 0;
    }
    pthread_mutex_lock(&server->mutex);
    playing = has_playing_audio_client_locked(server);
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
        if (client->playing &&
            (client->video_rtp_addr_len > 0 || client->audio_rtp_addr_len > 0)) {
            snapshot->playing_clients++;
            snprintf(info->state, sizeof(info->state), "playing");
        } else if (client->video_rtp_addr_len > 0 || client->audio_rtp_addr_len > 0) {
            snprintf(info->state, sizeof(info->state), "setup");
        } else {
            snprintf(info->state, sizeof(info->state), "connected");
        }
        sockaddr_to_ip_string((const struct sockaddr *)&client->peer_addr,
                              info->ip, sizeof(info->ip));
        info->rtsp_port = sockaddr_port((const struct sockaddr *)&client->peer_addr);
        info->video_rtp_port = sockaddr_port(
            (const struct sockaddr *)&client->video_rtp_addr);
        info->audio_rtp_port = sockaddr_port(
            (const struct sockaddr *)&client->audio_rtp_addr);
        snprintf(info->session_id, sizeof(info->session_id), "%s", client->session_id);
        info->connected_at_unix = client->connected_at_unix;
        info->connected_seconds = client->connected_monotonic > 0.0
                                      ? now - client->connected_monotonic
                                      : 0.0;
        info->video_rtp_packets_sent = client->video_rtp_packets_sent;
        info->audio_rtp_packets_sent = client->audio_rtp_packets_sent;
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
        client->video_setup = 0;
        client->audio_setup = 0;
        client->video_rtp_addr_len = 0;
        client->video_rtcp_addr_len = 0;
        client->audio_rtp_addr_len = 0;
        client->audio_rtcp_addr_len = 0;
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
    LOG_INFO("rtsp: client disconnected by control, ip=%s session=%s\n",
            client_ip, session_id);
    return 0;
}

unsigned long rtsp_h264_server_rtp_packets_sent(const rtsp_h264_server_t *server)
{
    return server ? server->video_rtp_packets_sent : 0;
}

unsigned long rtsp_h264_server_audio_rtp_packets_sent(const rtsp_h264_server_t *server)
{
    return server ? server->audio_rtp_packets_sent : 0;
}

unsigned long rtsp_h264_server_audio_rtp_bytes_sent(const rtsp_h264_server_t *server)
{
    return server ? server->audio_rtp_bytes_sent : 0;
}

unsigned long rtsp_h264_server_h264_frames_sent(const rtsp_h264_server_t *server)
{
    return server ? server->h264_frames_sent : 0;
}
