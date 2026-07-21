#ifndef RTSP_H264_SERVER_H
#define RTSP_H264_SERVER_H

#include <pthread.h>
#include <stddef.h>
#include <stdint.h>
#include <netinet/in.h>

#define RTSP_H264_MAX_CLIENTS 8
#define RTSP_CLIENT_IP_MAX 64
#define RTSP_H264_CLIENT_NOT_FOUND (-2)
#define RTSP_AUDIO_QUEUE_CAPACITY 32
#define RTSP_AUDIO_DECODER_CONFIG_MAX 64

typedef struct rtsp_h264_packet rtsp_h264_packet_t;
typedef struct rtsp_audio_packet rtsp_audio_packet_t;

/* HTTP 控制面等观察者使用的单客户端只读快照。 */
typedef struct rtsp_h264_client_info {
    char ip[RTSP_CLIENT_IP_MAX];
    uint16_t rtsp_port;
    uint16_t video_rtp_port;
    uint16_t audio_rtp_port;
    char session_id[32];
    char state[16];
    int64_t connected_at_unix;
    double connected_seconds;
    unsigned long video_rtp_packets_sent;
    unsigned long audio_rtp_packets_sent;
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
 * 轻量 RTSP/RTP H.264 + AAC 双轨服务配置。
 *
 * port/path/fps 可按业务修改；extra_data 通常传 MPP 编码器输出的 SPS/PPS，
 * 用来生成更完整的 SDP，允许播放器在收到第一帧前完成解码初始化。
 * audio_* 字段用于双轨 SDP 中的 AAC 媒体描述。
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
    /* 音频 SDP 参数。 */
    int audio_enabled;
    int audio_sample_rate;
    int audio_channels;
    uint32_t audio_frame_length;
    const uint8_t *audio_decoder_config;
    size_t audio_decoder_config_size;
} rtsp_h264_server_config_t;

/*
 * rtsp_h264_client_t
 * 单个 RTSP 播放器连接的运行态。
 *
 * 每个客户端有独立的控制线程、分别的视频/音频 RTP 目标地址和 RTP sequence；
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

    /* 视频轨 SETUP 完成标志和独立的 RTP/RTCP 目标地址。 */
    int video_setup;
    struct sockaddr_storage video_rtp_addr;
    socklen_t video_rtp_addr_len;
    struct sockaddr_storage video_rtcp_addr;
    socklen_t video_rtcp_addr_len;
    /* 该客户端独立的视频 RTP 包序号和发送统计。 */
    uint16_t video_seq;
    unsigned long video_rtp_packets_sent;
    unsigned long video_rtp_octets_sent;

    /* 音频轨 SETUP 完成标志和独立的 RTP/RTCP 目标地址。 */
    int audio_setup;
    struct sockaddr_storage audio_rtp_addr;
    socklen_t audio_rtp_addr_len;
    struct sockaddr_storage audio_rtcp_addr;
    socklen_t audio_rtcp_addr_len;
    /* 该客户端独立的音频 RTP 包序号和发送统计。 */
    uint16_t audio_seq;
    unsigned long audio_rtp_packets_sent;
    unsigned long audio_rtp_octets_sent;

    /* accept 时记录的 RTSP TCP 对端地址和连接时刻。 */
    struct sockaddr_storage peer_addr;
    socklen_t peer_addr_len;
    int64_t connected_at_unix;
    double connected_monotonic;
} rtsp_h264_client_t;

/*
 * rtsp_h264_server_t
 * 多客户端 RTSP 双轨（视频+H.264，音频+AAC）会话和 RTP 发包运行态。
 *
 * 对外由 init/deinit/send_h264/send_audio 管理；字段暴露在头文件中是为了静态分配，
 * 业务代码通常只读取统计信息，不直接修改。
 */
typedef struct rtsp_h264_server {
    /* RTSP 监听 socket。 */
    int listen_fd;

    /* 视频 RTP/RTCP UDP socket。 */
    int video_rtp_fd;
    int video_rtcp_fd;

    /* 音频 RTP/RTCP UDP socket。 */
    int audio_rtp_fd;
    int audio_rtcp_fd;

    /* RTSP 端口和视频帧率。 */
    int port;
    int fps;

    /* 线程循环和状态标志。 */
    int running;
    int thread_started;
    int mutex_initialized;

    /* RTSP URL 路径。 */
    char path[64];

    /* SDP 中的 H.264 SPS/PPS 参数。 */
    char sprop_parameter_sets[256];
    char profile_level_id[16];

    /* 音频 SDP 编解码参数。 */
    int audio_enabled;
    int audio_sample_rate;
    int audio_channels;
    uint32_t audio_frame_length;
    uint8_t audio_decoder_config[RTSP_AUDIO_DECODER_CONFIG_MAX];
    size_t audio_decoder_config_size;
    char audio_config_hex[RTSP_AUDIO_DECODER_CONFIG_MAX * 2 + 1];

    /* PLAY 后通知编码器强制 IDR 的回调。 */
    void (*request_idr)(void *opaque);
    void *request_idr_opaque;

    /* RTSP accept 线程及其互斥锁。 */
    pthread_t thread;

    /* 视频 RTP sender 线程。 */
    pthread_t video_rtp_thread;
    /* 音频 RTP sender 线程。 */
    pthread_t audio_rtp_thread;

    pthread_mutex_t mutex;
    pthread_cond_t video_packet_cond;
    pthread_cond_t audio_packet_cond;

    /* 固定容量客户端表，默认支持 8 个播放器同时观看。 */
    rtsp_h264_client_t clients[RTSP_H264_MAX_CLIENTS];

    /* 为新客户端生成简单递增的 RTSP session id。 */
    unsigned long next_session_id;

    /* 视频 RTP 时间戳、同步源 ID 和 PTS 基准。 */
    uint32_t video_timestamp;
    uint32_t video_ssrc;
    int64_t video_timestamp_base_us;

    /* 音频 RTP 时间戳、同步源 ID 和 PTS 基准。 */
    uint32_t audio_timestamp;
    uint32_t audio_ssrc;
    int64_t audio_timestamp_base_us;
    uint32_t audio_timestamp_base_rtp;

    /* RTCP CNAME，音视频共用使播放器能关联两个 SSRC。 */
    char rtcp_cname[64];

    /* 发送统计。 */
    unsigned long video_rtp_packets_sent;
    unsigned long audio_rtp_packets_sent;
    unsigned long audio_rtp_bytes_sent;
    unsigned long h264_frames_sent;
    unsigned long h264_packets_dropped;
    unsigned long audio_packets_dropped;

    /* 视频 packet 队列。 */
    int video_rtp_thread_started;
    int video_packet_cond_initialized;
    rtsp_h264_packet_t *video_packet_head;
    rtsp_h264_packet_t *video_packet_tail;
    int video_packet_count;
    int video_packet_capacity;

    /* 音频 packet 队列。 */
    int audio_rtp_thread_started;
    int audio_packet_cond_initialized;
    rtsp_audio_packet_t *audio_packet_head;
    rtsp_audio_packet_t *audio_packet_tail;
    int audio_packet_count;
    int audio_packet_capacity;
} rtsp_h264_server_t;

/* 启动 RTSP 监听线程，并准备视频和音频 RTP/RTCP UDP socket。 */
int rtsp_h264_server_init(rtsp_h264_server_t *server,
                          const rtsp_h264_server_config_t *cfg);

/* 停止线程、断开客户端并关闭所有 socket。 */
void rtsp_h264_server_deinit(rtsp_h264_server_t *server);

/* 深拷贝 Annex-B H.264 数据入队；内部视频 RTP sender 线程负责拆 NAL 和发包。 */
int rtsp_h264_server_send_h264(rtsp_h264_server_t *server,
                               const uint8_t *data,
                               size_t size);

/* 深拷贝 AAC 数据入队；内部音频 RTP sender 线程负责封包和发包。
 * pts_us 为 CLOCK_MONOTONIC 微秒时间戳，用于 RTP 时间戳计算。 */
int rtsp_h264_server_send_audio(rtsp_h264_server_t *server,
                                const uint8_t *data,
                                size_t size,
                                int64_t pts_us);

/* 返回当前是否至少有一个客户端处于 PLAY 状态。 */
int rtsp_h264_server_has_playing_client(rtsp_h264_server_t *server);

/* 返回当前是否至少有一个客户端启动了音频轨。 */
int rtsp_h264_server_has_audio_client(rtsp_h264_server_t *server);

/* 一次加锁复制当前在线客户端，返回后调用者可在锁外生成 JSON。 */
int rtsp_h264_server_clients_snapshot(rtsp_h264_server_t *server,
                                      rtsp_h264_clients_snapshot_t *snapshot);

/* 按 Session 主动关闭一个在线客户端；不存在时返回 RTSP_H264_CLIENT_NOT_FOUND。 */
int rtsp_h264_server_disconnect_client(rtsp_h264_server_t *server,
                                       const char *session_id);

/* 返回累计视频 RTP 包数量。 */
unsigned long rtsp_h264_server_rtp_packets_sent(const rtsp_h264_server_t *server);

/* 返回累计音频 RTP 包数量。 */
unsigned long rtsp_h264_server_audio_rtp_packets_sent(const rtsp_h264_server_t *server);

/* 返回累计音频 RTP 字节数。 */
unsigned long rtsp_h264_server_audio_rtp_bytes_sent(const rtsp_h264_server_t *server);

/* 返回累计送入 RTP 的 H.264 帧数量。 */
unsigned long rtsp_h264_server_h264_frames_sent(const rtsp_h264_server_t *server);

#endif
