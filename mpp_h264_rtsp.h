#ifndef MPP_H264_RTSP_H
#define MPP_H264_RTSP_H

#include "frame_queue.h"
#include "rtsp_h264_server.h"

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
    int idr_debug_frames_remaining;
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

#endif
