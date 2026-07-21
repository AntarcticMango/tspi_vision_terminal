#ifndef MPP_H264_RTSP_H
#define MPP_H264_RTSP_H

#include "capture/frame_queue.h"
#include "recording/h264_recorder.h"
#include "streaming/rtsp_h264_server.h"
#ifdef ENABLE_AUDIO_RECORDING
#include "audio/audio_capture.h"
#endif

#include <stddef.h>
#include <stdint.h>

#include <rk_mpi.h>
#include <mpp_buffer.h>
#include <mpp_frame.h>
#include <mpp_packet.h>

/*
 * mpp_h264_rtsp_config_t
 * MPP H.264 编码 + RTSP 输出配置。
 *
 * width/height 必须与输入 NV12 帧一致；fps/bitrate/rtsp_port/rtsp_path 可按
 * 清晰度、网络带宽和播放器访问 URL 调整。
 */
typedef struct mpp_h264_rtsp_config {
    /* 输入帧宽度，必须 >0。 */
    int width;
    /* 输入帧高度，必须 >0。 */
    int height;
    /* 编码帧率；<=0 使用 30。 */
    int fps;
    /* H.264 目标码率 bps；<=0 使用 4000000。 */
    int bitrate;
    /* RTSP 服务端口；<=0 使用 8554。 */
    int rtsp_port;
    /* RTSP 路径；NULL 使用 live。 */
    const char *rtsp_path;
    /* 分段 MP4 录像目录；上层负责显式选择，不能在 SD 失败时隐式回退。 */
    const char *record_dir;
    h264_recorder_storage_validator_fn recording_storage_validator;
    void *recording_storage_validator_opaque;
#ifdef ENABLE_AUDIO_RECORDING
    int audio_enabled;
    const char *audio_device;
    int audio_sample_rate;
    int audio_channels;
    int audio_bitrate;
#endif
} mpp_h264_rtsp_config_t;

/*
 * mpp_h264_rtsp_t
 * Rockchip MPP 编码器和 RTSP 服务的组合运行态。
 *
 * 由 mpp_h264_rtsp_init/deinit 管理；上层只需要持续调用 send_frame。
 */
typedef struct mpp_h264_rtsp {
    /* MPP 编码上下文和 API 表。 */
    MppCtx ctx;
    MppApi *mpi;
    /* 编码配置对象和输入帧 buffer 池。 */
    MppEncCfg enc_cfg;
    MppBufferGroup frame_group;
    /* 实际编码尺寸和 MPP 要求的 16 字节对齐 stride。 */
    int width;
    int height;
    int hor_stride;
    int ver_stride;
    /* 码控参数。 */
    int fps;
    int bitrate;
    /* 单帧 NV12 对齐后需要的字节数。 */
    size_t frame_size;
    /* RTSP PLAY 后由编码线程消费的强制 IDR 请求。 */
    pthread_mutex_t idr_mutex;
    int idr_mutex_initialized;
    int idr_request_pending;
    int restart_request_pending;
    int idr_debug_frames_remaining;
    pthread_mutex_t record_mutex;
    int record_mutex_initialized;
    /* 将编码 packet 异步封装为分段 fragmented MP4 的录像器。 */
    h264_recorder_t recorder;
#ifdef ENABLE_AUDIO_RECORDING
    audio_capture_t audio_capture;
    int audio_enabled;
#endif
    /* 内置 RTSP/RTP H.264 发送器。 */
    rtsp_h264_server_t rtsp_server;
    /* 编码输入、输出包和错误统计。 */
    unsigned long frames_in;
    unsigned long packets_out;
    unsigned long encode_errors;
} mpp_h264_rtsp_t;

/* 初始化 MPP H.264 编码器和 RTSP 服务。 */
int mpp_h264_rtsp_init(mpp_h264_rtsp_t *streamer,
                       const mpp_h264_rtsp_config_t *cfg);

/* 编码一帧 NV12 数据并推送给 RTSP/RTP 发送器。 */
int mpp_h264_rtsp_send_frame(mpp_h264_rtsp_t *streamer,
                             const video_frame_t *frame);

/* 线程安全地请求编码线程在下一帧尽快产生 IDR。 */
int mpp_h264_rtsp_request_idr(mpp_h264_rtsp_t *streamer);

/* 线程安全地请求编码线程重置编码器并输出新的 IDR。 */
int mpp_h264_rtsp_request_restart(mpp_h264_rtsp_t *streamer);

/* 开始/停止保存10分钟分段的 fragmented MP4 录像。 */
int mpp_h264_rtsp_record_start(mpp_h264_rtsp_t *streamer);
int mpp_h264_rtsp_record_stop(mpp_h264_rtsp_t *streamer);
void mpp_h264_rtsp_record_snapshot(mpp_h264_rtsp_t *streamer,
                                   h264_recorder_snapshot_t *snapshot);
int mpp_h264_rtsp_set_record_directory(mpp_h264_rtsp_t *streamer,
                                       const char *directory);
int mpp_h264_rtsp_set_storage_policy(mpp_h264_rtsp_t *streamer,
                                     int full_policy,
                                     uint64_t minimum_free_bytes);
#ifdef ENABLE_AUDIO_RECORDING
void mpp_h264_rtsp_audio_snapshot(mpp_h264_rtsp_t *streamer,
                                  audio_capture_snapshot_t *snapshot);
#endif

/* 释放 RTSP 服务、MPP 编码器配置和 buffer 池。 */
void mpp_h264_rtsp_deinit(mpp_h264_rtsp_t *streamer);

/* 返回送入编码器的帧数。 */
unsigned long mpp_h264_rtsp_frames_in(const mpp_h264_rtsp_t *streamer);

/* 返回编码器输出的 H.264 packet 数量。 */
unsigned long mpp_h264_rtsp_packets_out(const mpp_h264_rtsp_t *streamer);

/* 返回编码失败或输入不合法次数。 */
unsigned long mpp_h264_rtsp_encode_errors(const mpp_h264_rtsp_t *streamer);

/* 返回底层 RTSP/RTP 实际发送的 RTP 包数量。 */
unsigned long mpp_h264_rtsp_rtp_packets_sent(const mpp_h264_rtsp_t *streamer);

/* 返回底层 RTSP/RTP 音频 RTP 包数、字节数和丢包数。 */
unsigned long mpp_h264_rtsp_audio_rtp_packets_sent(const mpp_h264_rtsp_t *streamer);
unsigned long mpp_h264_rtsp_audio_rtp_bytes_sent(const mpp_h264_rtsp_t *streamer);
unsigned long mpp_h264_rtsp_audio_rtp_dropped(const mpp_h264_rtsp_t *streamer);

/* 返回当前 RTSP 在线/播放客户端的线程安全快照。 */
int mpp_h264_rtsp_clients_snapshot(mpp_h264_rtsp_t *streamer,
                                   rtsp_h264_clients_snapshot_t *snapshot);

/* 按 RTSP Session 主动断开客户端。 */
int mpp_h264_rtsp_disconnect_client(mpp_h264_rtsp_t *streamer,
                                    const char *session_id);

#endif
