#ifndef RTSP_H264_SERVER_H
#define RTSP_H264_SERVER_H

#include <pthread.h>
#include <stddef.h>
#include <stdint.h>
#include <netinet/in.h>

#define RTSP_H264_MAX_CLIENTS 8
#define RTSP_CLIENT_IP_MAX 64
#define RTSP_H264_CLIENT_NOT_FOUND (-2)

typedef struct rtsp_h264_packet rtsp_h264_packet_t;

/* HTTP 控制面等观察者使用的单客户端只读快照。 */
typedef struct rtsp_h264_client_info {
    char ip[RTSP_CLIENT_IP_MAX];
    uint16_t rtsp_port;
    uint16_t rtp_port;
    char session_id[32];
    char state[16];
    int64_t connected_at_unix;
    double connected_seconds;
    unsigned long rtp_packets_sent;
} rtsp_h264_client_info_t;

typedef struct rtsp_h264_clients_snapshot {
    int active_clients;
    int playing_clients;
    int capacity;
    int client_count;
    rtsp_h264_client_info_t clients[RTSP_H264_MAX_CLIENTS];
} rtsp_h264_clients_snapshot_t;

/*
 * rtsp_h264_server_config_t
 * 轻量 RTSP/RTP H.264 服务配置。
 *
 * port/path/fps 可按业务修改；extra_data 通常传 MPP 编码器输出的 SPS/PPS，
 * 用来生成更完整的 SDP，允许播放器在收到第一帧前完成解码初始化。
 */
typedef struct rtsp_h264_server_config {
    /* RTSP TCP 监听端口；<=0 使用 8554。 */
    int port;
    /* RTSP URL 路径，例如 live；NULL 或空路径使用 live。 */
    const char *path;
    /* 视频帧率，用于 RTP 90kHz 时间戳递增；<=0 使用 30。 */
    int fps;
    /* H.264 extra data，通常包含 Annex-B 格式 SPS/PPS。 */
    const uint8_t *extra_data;
    /* extra_data 字节数。 */
    size_t extra_data_size;
    /* PLAY 后请求上游编码器尽快产生 IDR；可为 NULL。 */
    void (*request_idr)(void *opaque);
    void *request_idr_opaque;
} rtsp_h264_server_config_t;

/*
 * rtsp_h264_client_t
 * 单个 RTSP 播放器连接的运行态。
 *
 * 每个客户端有独立的控制线程、RTP 目标地址和 RTP sequence；
 * RTP sequence 只由服务端内部 RTP sender 线程发送成功后递增。
 */
typedef struct rtsp_h264_client {
    /* 客户端 RTSP TCP socket；空槽或已断开时为 -1。 */
    int fd;
    /* 槽位是否正在被一个客户端占用。 */
    int active;
    /* PLAY 后置 1，TEARDOWN/断开后清 0。 */
    int playing;
    /* 客户端控制线程是否已经创建。 */
    int thread_started;
    /* 这个客户端的 RTSP session id。 */
    char session_id[32];
    /* 客户端控制线程句柄。 */
    pthread_t thread;
    /* PLAY 前由 SETUP 填好的客户端 RTP 目标地址。 */
    struct sockaddr_storage rtp_addr;
    socklen_t rtp_addr_len;
    /* accept 时记录的 RTSP TCP 对端地址和连接时刻。 */
    struct sockaddr_storage peer_addr;
    socklen_t peer_addr_len;
    int64_t connected_at_unix;
    double connected_monotonic;
    /* 该客户端独立的 RTP 包序号。 */
    uint16_t seq;
    /* 该客户端累计发送成功的 RTP 包数量。 */
    unsigned long rtp_packets_sent;
} rtsp_h264_client_t;

/*
 * rtsp_h264_server_t
 * 多客户端 RTSP 会话和 RTP 发包运行态。
 *
 * 对外由 init/deinit/send_h264 管理；字段暴露在头文件中是为了静态分配，
 * 业务代码通常只读取统计信息，不直接修改。
 */
typedef struct rtsp_h264_server {
    /* RTSP 监听 socket。 */
    int listen_fd;
    /* RTP/RTCP UDP socket，SETUP 时返回给播放器。 */
    int rtp_fd;
    int rtcp_fd;
    /* RTSP 端口和视频帧率。 */
    int port;
    int fps;
    /* 线程循环和状态标志。 */
    int running;
    int thread_started;
    int mutex_initialized;
    /* RTSP URL 路径和固定 session 字符串。 */
    char path[64];
    /* SDP 中的 H.264 SPS/PPS 参数。 */
    char sprop_parameter_sets[256];
    char profile_level_id[16];
    /* PLAY 后通知编码器强制 IDR 的回调。 */
    void (*request_idr)(void *opaque);
    void *request_idr_opaque;
    /* RTSP accept 线程及其互斥锁。 */
    pthread_t thread;
    /* RTP sender 线程独占 UDP 发包、sequence、timestamp 和 packet buffer。 */
    pthread_t rtp_thread;
    pthread_mutex_t mutex;
    pthread_cond_t packet_cond;
    /* 固定容量客户端表，默认支持 8 个播放器同时观看。 */
    rtsp_h264_client_t clients[RTSP_H264_MAX_CLIENTS];
    /* 为新客户端生成简单递增的 RTSP session id。 */
    unsigned long next_session_id;
    /* RTP 时间戳和同步源 ID。 */
    uint32_t timestamp;
    uint32_t ssrc;
    /* 发送统计。 */
    unsigned long rtp_packets_sent;
    unsigned long h264_frames_sent;
    unsigned long h264_packets_dropped;
    int rtp_thread_started;
    int packet_cond_initialized;
    rtsp_h264_packet_t *packet_head;
    rtsp_h264_packet_t *packet_tail;
    int packet_count;
    int packet_capacity;
} rtsp_h264_server_t;

/* 启动 RTSP 监听线程，并准备 RTP/RTCP UDP socket。 */
int rtsp_h264_server_init(rtsp_h264_server_t *server,
                          const rtsp_h264_server_config_t *cfg);

/* 停止线程、断开客户端并关闭所有 socket。 */
void rtsp_h264_server_deinit(rtsp_h264_server_t *server);

/* 深拷贝 Annex-B H.264 数据入队；内部 RTP sender 线程负责拆 NAL 和发包。 */
int rtsp_h264_server_send_h264(rtsp_h264_server_t *server,
                               const uint8_t *data,
                               size_t size);

/* 返回当前是否至少有一个客户端处于 PLAY 状态。 */
int rtsp_h264_server_has_playing_client(rtsp_h264_server_t *server);

/* 一次加锁复制当前在线客户端，返回后调用者可在锁外生成 JSON。 */
int rtsp_h264_server_clients_snapshot(rtsp_h264_server_t *server,
                                      rtsp_h264_clients_snapshot_t *snapshot);

/* 按 Session 主动关闭一个在线客户端；不存在时返回 RTSP_H264_CLIENT_NOT_FOUND。 */
int rtsp_h264_server_disconnect_client(rtsp_h264_server_t *server,
                                       const char *session_id);

/* 返回累计 RTP 包数量。 */
unsigned long rtsp_h264_server_rtp_packets_sent(const rtsp_h264_server_t *server);

/* 返回累计送入 RTP 的 H.264 帧数量。 */
unsigned long rtsp_h264_server_h264_frames_sent(const rtsp_h264_server_t *server);

#endif
