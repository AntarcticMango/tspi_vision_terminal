#include "streaming/mpp_h264_rtsp.h"
#include "common/utils.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <linux/videodev2.h>

#include <mpp_meta.h>

#include "common/logger.h"

#define MPP_ALIGN_16(x) (((x) + 15) & (~15))

/*
 * mpp_ret_ok
 * 统一检查 MPP_RET，失败时打印当前操作名，减少重复错误处理。
 *
 * 参数:
 *   ret  MPP API 返回码。
 *   what 当前检查的操作名，用于错误日志。
 *
 * 返回值:
 *   0  表示 ret == MPP_OK。
 *  -1  表示 MPP 调用失败。
 */
static int mpp_ret_ok(MPP_RET ret, const char *what)
{
    if (ret == MPP_OK) {
        return 0;
    }

    LOG_ERROR("mpp_h264_rtsp: %s failed, ret=%d\n", what, ret);
    return -1;
}

/*
 * mpp_h264_rtsp_request_idr_cb
 * RTSP PLAY 后由 RTSP 层回调，标记编码链路需要尽快输出 IDR。
 *
 * 参数:
 *   opaque 回调上下文，实际类型是 mpp_h264_rtsp_t *。
 *
 * 返回值:
 *   无。
 */
static void mpp_h264_rtsp_request_idr_cb(void *opaque)
{
    mpp_h264_rtsp_t *streamer = (mpp_h264_rtsp_t *)opaque;

    if (mpp_h264_rtsp_request_idr(streamer) == 0) {
        LOG_INFO("mpp_h264_rtsp: IDR requested after RTSP PLAY\n");
    }
}

/*
 * mpp_h264_rtsp_request_idr
 * 供 RTSP PLAY 回调和 HTTP 控制线程共用的异步 IDR 请求入口。
 *
 * 本函数不直接调用 MPP 编码 API，只在互斥锁保护下设置待处理标志；真正的
 * reset/IDR 操作由编码主线程在 mpp_h264_rtsp_send_frame 中消费，避免多个线程
 * 同时操作 MPP 上下文。
 *
 * 返回值:
 *   0  请求已记录，编码线程会在后续帧处理。
 *  -1  编码器上下文未初始化或正在退出。
 */
int mpp_h264_rtsp_request_idr(mpp_h264_rtsp_t *streamer)
{
    if (!streamer || !streamer->idr_mutex_initialized) {
        return -1;
    }
    pthread_mutex_lock(&streamer->idr_mutex);
    streamer->idr_request_pending = 1;
    streamer->idr_debug_frames_remaining = 60;
    pthread_mutex_unlock(&streamer->idr_mutex);
    return 0;
}

int mpp_h264_rtsp_request_restart(mpp_h264_rtsp_t *streamer)
{
    if (!streamer || !streamer->idr_mutex_initialized) return -1;
    pthread_mutex_lock(&streamer->idr_mutex);
    streamer->restart_request_pending = 1;
    streamer->idr_request_pending = 1;
    streamer->idr_debug_frames_remaining = 60;
    pthread_mutex_unlock(&streamer->idr_mutex);
    return 0;
}

static int mpp_h264_rtsp_take_restart_request(mpp_h264_rtsp_t *streamer)
{
    int pending;
    if (!streamer || !streamer->idr_mutex_initialized) return 0;
    pthread_mutex_lock(&streamer->idr_mutex);
    pending = streamer->restart_request_pending;
    streamer->restart_request_pending = 0;
    pthread_mutex_unlock(&streamer->idr_mutex);
    return pending;
}

int mpp_h264_rtsp_record_start(mpp_h264_rtsp_t *streamer)
{
    int result;
    if (!streamer || !streamer->recorder.initialized) return -1;
    pthread_mutex_lock(&streamer->record_mutex);
#ifdef ENABLE_AUDIO_RECORDING
    if (streamer->audio_enabled &&
        audio_capture_start(&streamer->audio_capture) < 0) {
        LOG_ERROR("mpp_h264_rtsp: audio capture cannot start\n");
        pthread_mutex_unlock(&streamer->record_mutex);
        return -1;
    }
#endif
    result = h264_recorder_start(&streamer->recorder);
    if (result == 0) result = mpp_h264_rtsp_request_idr(streamer);
    if (result < 0) {
#ifdef ENABLE_AUDIO_RECORDING
        if (streamer->audio_enabled) {
            (void)audio_capture_stop(&streamer->audio_capture);
        }
#endif
        (void)h264_recorder_stop(&streamer->recorder);
    }
    pthread_mutex_unlock(&streamer->record_mutex);
    return result;
}

int mpp_h264_rtsp_record_stop(mpp_h264_rtsp_t *streamer)
{
    int result;
    if (!streamer || !streamer->recorder.initialized) return -1;
    pthread_mutex_lock(&streamer->record_mutex);
#ifdef ENABLE_AUDIO_RECORDING
    if (streamer->audio_enabled) {
        (void)audio_capture_stop(&streamer->audio_capture);
    }
#endif
    result = h264_recorder_stop(&streamer->recorder);
    pthread_mutex_unlock(&streamer->record_mutex);
    return result;
}

void mpp_h264_rtsp_record_snapshot(mpp_h264_rtsp_t *streamer,
                                   h264_recorder_snapshot_t *snapshot)
{
    h264_recorder_snapshot(streamer ? &streamer->recorder : NULL, snapshot);
}

int mpp_h264_rtsp_set_record_directory(mpp_h264_rtsp_t *streamer,
                                       const char *directory)
{
    if (!streamer) return -1;
    return h264_recorder_set_directory(&streamer->recorder, directory);
}

int mpp_h264_rtsp_set_storage_policy(mpp_h264_rtsp_t *streamer,
                                     int full_policy,
                                     uint64_t minimum_free_bytes)
{
    if (!streamer) return -1;
    return h264_recorder_set_storage_policy(&streamer->recorder, full_policy,
                                            minimum_free_bytes);
}

#ifdef ENABLE_AUDIO_RECORDING
static int record_audio_packet(void *opaque, const void *data, size_t size,
                               int64_t pts_us, uint32_t duration_samples)
{
    mpp_h264_rtsp_t *streamer = opaque;
    return h264_recorder_push_audio(&streamer->recorder, data, size, pts_us,
                                    duration_samples);
}

void mpp_h264_rtsp_audio_snapshot(mpp_h264_rtsp_t *streamer,
                                  audio_capture_snapshot_t *snapshot)
{
    audio_capture_snapshot(streamer && streamer->audio_enabled
                               ? &streamer->audio_capture : NULL,
                           snapshot);
}

static void stop_recording_if_av_state_mismatched(
    mpp_h264_rtsp_t *streamer)
{
    int recording_active;
    int audio_running;
    if (!streamer || !streamer->audio_enabled) return;
    pthread_mutex_lock(&streamer->record_mutex);
    recording_active = h264_recorder_is_active(&streamer->recorder);
    audio_running = audio_capture_is_running(&streamer->audio_capture);
    if (recording_active != audio_running) {
        LOG_ERROR("mpp_h264_rtsp: audio/video recording state diverged; "
                  "finalizing current recording\n");
        (void)audio_capture_stop(&streamer->audio_capture);
        (void)h264_recorder_stop(&streamer->recorder);
    }
    pthread_mutex_unlock(&streamer->record_mutex);
}
#endif

/*
 * mpp_h264_rtsp_take_idr_request
 * 读取并清除待处理的 IDR 请求标志。
 *
 * 参数:
 *   streamer MPP + RTSP 推流上下文。
 *
 * 返回值:
 *   1 表示存在一次待处理 IDR 请求。
 *   0 表示没有请求或上下文不可用。
 */
static int mpp_h264_rtsp_take_idr_request(mpp_h264_rtsp_t *streamer)
{
    int pending = 0;

    if (!streamer || !streamer->idr_mutex_initialized) {
        return 0;
    }

    pthread_mutex_lock(&streamer->idr_mutex);
    pending = streamer->idr_request_pending;
    streamer->idr_request_pending = 0;
    pthread_mutex_unlock(&streamer->idr_mutex);

    return pending;
}

/*
 * mpp_h264_rtsp_take_debug_frame
 * 读取调试帧计数，决定当前帧是否打印详细 H.264/编码日志。
 *
 * 参数:
 *   streamer MPP + RTSP 推流上下文。
 *
 * 返回值:
 *   1 表示当前帧需要打印调试信息。
 *   0 表示不需要打印或上下文不可用。
 */
static int mpp_h264_rtsp_take_debug_frame(mpp_h264_rtsp_t *streamer)
{
    int enabled = 0;

    if (!streamer || !streamer->idr_mutex_initialized) {
        return 0;
    }

    pthread_mutex_lock(&streamer->idr_mutex);
    if (streamer->idr_debug_frames_remaining > 0) {
        streamer->idr_debug_frames_remaining--;
        enabled = 1;
    }
    pthread_mutex_unlock(&streamer->idr_mutex);

    return enabled;
}

/*
 * deinit_encoder
 * 释放 MPP 编码器相关资源，包括编码配置、buffer group 和 MPP 上下文。
 *
 * 参数:
 *   streamer MPP + RTSP 推流上下文。传入 NULL 时函数直接返回。
 *
 * 返回值:
 *   无。
 */
static void deinit_encoder(mpp_h264_rtsp_t *streamer)
{
    if (!streamer) {
        return;
    }

    if (streamer->enc_cfg) {
        mpp_enc_cfg_deinit(streamer->enc_cfg);
        streamer->enc_cfg = NULL;
    }

    if (streamer->frame_group) {
        mpp_buffer_group_put(streamer->frame_group);
        streamer->frame_group = NULL;
    }

    if (streamer->ctx) {
        mpp_destroy(streamer->ctx);
        streamer->ctx = NULL;
        streamer->mpi = NULL;
    }
}



/*
 * debug_h264_packet_nals
 * 解析并打印一段 H.264 packet 中包含的 NAL 类型和大小。
 *
 * 参数:
 *   data H.264 packet 数据地址。
 *   size H.264 packet 数据大小。
 *
 * 返回值:
 *   无。
 */
#ifdef DEBUG
static void debug_h264_packet_nals(const uint8_t *data, size_t size)
{
    const uint8_t *end = data + size;
    const uint8_t *p = data;
    int nal_count = 0;
    int saw_idr = 0;

    while (p < end) {
        int start_size = 0;
        const uint8_t *start = find_h264_start_code(p, end, &start_size);
        if (!start) {
            if (nal_count == 0 && p < end) {
                uint8_t nal_type = p[0] & 0x1f;
                LOG_DEBUG("mpp_h264_rtsp: debug packet raw_nal type=%u size=%zu\n",
                        (unsigned int)nal_type,
                        size);
            }
            break;
        }

        const uint8_t *nal = start + start_size;
        int next_start_size = 0;
        const uint8_t *next = find_h264_start_code(nal, end, &next_start_size);
        const uint8_t *nal_end = next ? next : end;

        while (nal_end > nal && nal_end[-1] == 0x00) {
            nal_end--;
        }

        if (nal < nal_end) {
            uint8_t nal_type = nal[0] & 0x1f;
            nal_count++;
            if (nal_type == 5) {
                saw_idr = 1;
            }
            LOG_DEBUG("mpp_h264_rtsp: debug packet nal[%d] type=%u size=%zu\n",
                    nal_count,
                    (unsigned int)nal_type,
                    (size_t)(nal_end - nal));
        }

        p = nal_end;
    }

    LOG_DEBUG("mpp_h264_rtsp: debug packet summary nal_count=%d saw_idr=%s\n",
            nal_count,
            saw_idr ? "yes" : "no");
}
#endif

/*
 * configure_encoder
 * 配置 MPP H.264 编码参数，包括 NV12 输入、CBR 码控、帧率、GOP 和 profile。
 *
 * 参数:
 *   streamer 已创建并初始化 MPP ctx/mpi 的推流上下文。
 *
 * 返回值:
 *   0  表示编码参数配置成功。
 *  -1  表示读取或写入 MPP 编码配置失败。
 */
static int configure_encoder(mpp_h264_rtsp_t *streamer)
{
    MPP_RET ret;

    ret = mpp_enc_cfg_init(&streamer->enc_cfg);
    if (mpp_ret_ok(ret, "mpp_enc_cfg_init") < 0) {
        return -1;
    }

    ret = streamer->mpi->control(streamer->ctx, MPP_ENC_GET_CFG, streamer->enc_cfg);
    if (mpp_ret_ok(ret, "MPP_ENC_GET_CFG") < 0) {
        return -1;
    }

    mpp_enc_cfg_set_s32(streamer->enc_cfg, "prep:width", streamer->width);
    mpp_enc_cfg_set_s32(streamer->enc_cfg, "prep:height", streamer->height);
    mpp_enc_cfg_set_s32(streamer->enc_cfg, "prep:hor_stride", streamer->hor_stride);
    mpp_enc_cfg_set_s32(streamer->enc_cfg, "prep:ver_stride", streamer->ver_stride);
    mpp_enc_cfg_set_s32(streamer->enc_cfg, "prep:format", MPP_FMT_YUV420SP);

    mpp_enc_cfg_set_s32(streamer->enc_cfg, "rc:mode", MPP_ENC_RC_MODE_CBR);
    mpp_enc_cfg_set_s32(streamer->enc_cfg, "rc:bps_target", streamer->bitrate);
    mpp_enc_cfg_set_s32(streamer->enc_cfg, "rc:bps_max", streamer->bitrate * 17 / 16);
    mpp_enc_cfg_set_s32(streamer->enc_cfg, "rc:bps_min", streamer->bitrate * 15 / 16);
    mpp_enc_cfg_set_s32(streamer->enc_cfg, "rc:fps_in_flex", 0);
    mpp_enc_cfg_set_s32(streamer->enc_cfg, "rc:fps_in_num", streamer->fps);
    mpp_enc_cfg_set_s32(streamer->enc_cfg, "rc:fps_in_denorm", 1);
    mpp_enc_cfg_set_s32(streamer->enc_cfg, "rc:fps_out_flex", 0);
    mpp_enc_cfg_set_s32(streamer->enc_cfg, "rc:fps_out_num", streamer->fps);
    mpp_enc_cfg_set_s32(streamer->enc_cfg, "rc:fps_out_denorm", 1);
    mpp_enc_cfg_set_s32(streamer->enc_cfg, "rc:gop", streamer->fps * 2);

    mpp_enc_cfg_set_s32(streamer->enc_cfg, "codec:type", MPP_VIDEO_CodingAVC);
    mpp_enc_cfg_set_s32(streamer->enc_cfg, "h264:profile", 100);
    mpp_enc_cfg_set_s32(streamer->enc_cfg, "h264:level", 40);
    mpp_enc_cfg_set_s32(streamer->enc_cfg, "h264:cabac_en", 1);
    mpp_enc_cfg_set_s32(streamer->enc_cfg, "h264:cabac_idc", 0);
    mpp_enc_cfg_set_s32(streamer->enc_cfg, "h264:trans8x8", 1);

    ret = streamer->mpi->control(streamer->ctx, MPP_ENC_SET_CFG, streamer->enc_cfg);
    if (mpp_ret_ok(ret, "MPP_ENC_SET_CFG") < 0) {
        return -1;
    }

    MppEncHeaderMode header_mode = MPP_ENC_HEADER_MODE_EACH_IDR;
    ret = streamer->mpi->control(streamer->ctx, MPP_ENC_SET_HEADER_MODE, &header_mode);
    if (ret == MPP_OK) {
        LOG_INFO("mpp_h264_rtsp: encoder will attach SPS/PPS on each IDR\n");
    } else {
        LOG_ERROR("mpp_h264_rtsp: warning: MPP_ENC_SET_HEADER_MODE failed, ret=%d\n", ret);
    }

    return 0;
}

/*
 * init_encoder
 * 创建 MPP 编码上下文，初始化 AVC 编码器，并申请输入帧 buffer group。
 *
 * 参数:
 *   streamer 推流上下文，函数会初始化其中的 MPP ctx/mpi 和 frame_group。
 *
 * 返回值:
 *   0  表示编码器初始化成功。
 *  -1  表示 MPP 创建、初始化、配置或 buffer group 申请失败。
 */
static int init_encoder(mpp_h264_rtsp_t *streamer)
{
    MPP_RET ret;

    ret = mpp_create(&streamer->ctx, &streamer->mpi);
    if (mpp_ret_ok(ret, "mpp_create") < 0) {
        return -1;
    }

    ret = mpp_init(streamer->ctx, MPP_CTX_ENC, MPP_VIDEO_CodingAVC);
    if (mpp_ret_ok(ret, "mpp_init") < 0) {
        return -1;
    }

    if (configure_encoder(streamer) < 0) {
        return -1;
    }

    ret = mpp_buffer_group_get_internal(&streamer->frame_group, MPP_BUFFER_TYPE_ION);
    if (mpp_ret_ok(ret, "mpp_buffer_group_get_internal") < 0) {
        return -1;
    }

    return 0;
}

/*
 * reset_encoder_for_idr
 * 在已有编码输出后收到 PLAY 请求时，尝试 reset 编码器以便后续输出新 IDR。
 *
 * 参数:
 *   streamer MPP + RTSP 推流上下文。
 *
 * 返回值:
 *   0  表示 reset 成功。
 *  -1  表示上下文非法、reset 不可用或 reset 失败。
 */
static int reset_encoder_for_idr(mpp_h264_rtsp_t *streamer)
{
    MPP_RET ret;

    if (!streamer) {
        return -1;
    }

    if (!streamer->ctx || !streamer->mpi || !streamer->mpi->reset) {
        LOG_WARN("mpp_h264_rtsp: warning: encoder reset unavailable\n");
        return -1;
    }

    ret = streamer->mpi->reset(streamer->ctx);
    if (ret != MPP_OK) {
        streamer->encode_errors++;
        LOG_ERROR("mpp_h264_rtsp: warning: encoder reset failed, ret=%d\n", ret);
        return -1;
    }

    LOG_INFO("mpp_h264_rtsp: encoder reset for a new IDR\n");
    return 0;
}

/*
 * read_encoder_extra_data
 * 读取编码器输出的 SPS/PPS extra data，供 RTSP SDP 描述使用。
 *
 * 参数:
 *   streamer MPP + RTSP 推流上下文。
 *   out_data 输出参数，成功读取时保存 malloc 得到的 extra data 拷贝。
 *   out_size 输出参数，保存 extra data 字节数。
 *
 * 返回值:
 *   0  表示读取流程完成；没有 extra data 时 out_data 为 NULL、out_size 为 0。
 *  -1  表示参数非法或内存分配失败。
 *
 * 注意:
 *   调用者负责 free(*out_data)。
 */
static int read_encoder_extra_data(mpp_h264_rtsp_t *streamer,
                                   uint8_t **out_data,
                                   size_t *out_size)
{
    MppPacket packet = NULL;
    MPP_RET ret;

    if (!out_data || !out_size) {
        return -1;
    }

    *out_data = NULL;
    *out_size = 0;

    ret = streamer->mpi->control(streamer->ctx, MPP_ENC_GET_EXTRA_INFO, &packet);
    if (ret != MPP_OK || !packet) {
        LOG_WARN("mpp_h264_rtsp: warning: cannot get encoder extra info, ret=%d\n", ret);
        return 0;
    }

    void *pos = mpp_packet_get_pos(packet);
    size_t len = mpp_packet_get_length(packet);
    if (pos && len > 0) {
        uint8_t *copy = malloc(len);
        if (!copy) {
            perror("mpp_h264_rtsp malloc extra_data");
            mpp_packet_deinit(&packet);
            return -1;
        }
        memcpy(copy, pos, len);
        *out_data = copy;
        *out_size = len;
    }

    mpp_packet_deinit(&packet);
    return 0;
}

/*
 * mpp_h264_rtsp_init
 * 初始化 MPP 编码器和 RTSP 服务；宽高必须来自实际摄像头输出格式。
 *
 * 参数:
 *   streamer 推流上下文，函数会初始化 MPP 编码器、IDR 锁和 RTSP 服务。
 *   cfg      编码和 RTSP 配置，包括宽高、fps、码率、端口和路径。
 *
 * 返回值:
 *   0  表示初始化成功。
 *  -1  表示参数非法、互斥锁初始化失败、MPP 初始化失败或 RTSP 初始化失败。
 */
int mpp_h264_rtsp_init(mpp_h264_rtsp_t *streamer,
                       const mpp_h264_rtsp_config_t *cfg)
{
    if (!streamer || !cfg || cfg->width <= 0 || cfg->height <= 0) {
        return -1;
    }

    memset(streamer, 0, sizeof(*streamer));
    streamer->width = cfg->width;
    streamer->height = cfg->height;
    streamer->hor_stride = MPP_ALIGN_16(cfg->width);
    streamer->ver_stride = MPP_ALIGN_16(cfg->height);
    streamer->fps = cfg->fps > 0 ? cfg->fps : 30;
    streamer->bitrate = cfg->bitrate > 0 ? cfg->bitrate : 4000000;
    streamer->frame_size = (size_t)streamer->hor_stride * (size_t)streamer->ver_stride * 3 / 2;

    if (pthread_mutex_init(&streamer->idr_mutex, NULL) == 0) {
        streamer->idr_mutex_initialized = 1;
    } else {
        perror("mpp_h264_rtsp pthread_mutex_init idr");
        return -1;
    }
    if (pthread_mutex_init(&streamer->record_mutex, NULL) == 0) {
        streamer->record_mutex_initialized = 1;
    } else {
        perror("mpp_h264_rtsp pthread_mutex_init record");
        mpp_h264_rtsp_deinit(streamer);
        return -1;
    }

    if (init_encoder(streamer) < 0) {
        mpp_h264_rtsp_deinit(streamer);
        return -1;
    }

    uint8_t *extra_data = NULL;
    size_t extra_data_size = 0;
    if (read_encoder_extra_data(streamer, &extra_data, &extra_data_size) < 0) {
        mpp_h264_rtsp_deinit(streamer);
        return -1;
    }

    rtsp_h264_server_config_t rtsp_cfg = {
        .port = cfg->rtsp_port > 0 ? cfg->rtsp_port : 8554,
        .path = cfg->rtsp_path ? cfg->rtsp_path : "live",
        .fps = streamer->fps,
        .extra_data = extra_data,
        .extra_data_size = extra_data_size,
        .request_idr = mpp_h264_rtsp_request_idr_cb,
        .request_idr_opaque = streamer,
    };

    int ret = rtsp_h264_server_init(&streamer->rtsp_server, &rtsp_cfg);

    if (ret < 0) {
        free(extra_data);
        mpp_h264_rtsp_deinit(streamer);
        return -1;
    }

    h264_recorder_config_t recorder_cfg = {
        .directory = cfg->record_dir ? cfg->record_dir : "./recordings",
        .width = streamer->width,
        .height = streamer->height,
        .fps = streamer->fps,
        .segment_duration_seconds = H264_RECORDER_DEFAULT_SEGMENT_SECONDS,
        .codec_extra_data = extra_data,
        .codec_extra_data_size = extra_data_size,
        .storage_validator = cfg->recording_storage_validator,
        .storage_validator_opaque = cfg->recording_storage_validator_opaque,
    };
#ifdef ENABLE_AUDIO_RECORDING
    if (cfg->audio_enabled) {
        audio_capture_config_t audio_cfg = {
            .device = cfg->audio_device ? cfg->audio_device
                                        : "hw:CARD=Device,DEV=0",
            .sample_rate = cfg->audio_sample_rate > 0
                               ? cfg->audio_sample_rate : 48000,
            .channels = cfg->audio_channels > 0 ? cfg->audio_channels : 1,
            .bitrate = cfg->audio_bitrate > 0 ? cfg->audio_bitrate : 64000,
            .packet_callback = record_audio_packet,
            .packet_opaque = streamer,
        };
        size_t decoder_config_size = 0;
        const uint8_t *decoder_config;
        if (audio_capture_init(&streamer->audio_capture, &audio_cfg) < 0) {
            free(extra_data);
            LOG_ERROR("mpp_h264_rtsp: cannot initialize ALSA/FDK-AAC audio\n");
            mpp_h264_rtsp_deinit(streamer);
            return -1;
        }
        streamer->audio_enabled = 1;
        decoder_config = audio_capture_decoder_config(
            &streamer->audio_capture, &decoder_config_size);
        recorder_cfg.audio.enabled = 1;
        recorder_cfg.audio.sample_rate = audio_cfg.sample_rate;
        recorder_cfg.audio.channels = audio_cfg.channels;
        recorder_cfg.audio.bitrate = audio_cfg.bitrate;
        recorder_cfg.audio.frame_length =
            audio_capture_frame_length(&streamer->audio_capture);
        if (!decoder_config || decoder_config_size == 0 ||
            decoder_config_size >
                sizeof(recorder_cfg.audio.decoder_config)) {
            free(extra_data);
            mpp_h264_rtsp_deinit(streamer);
            return -1;
        }
        memcpy(recorder_cfg.audio.decoder_config, decoder_config,
               decoder_config_size);
        recorder_cfg.audio.decoder_config_size = decoder_config_size;
    }
#endif
    if (h264_recorder_init(&streamer->recorder, &recorder_cfg) < 0) {
        free(extra_data);
        LOG_ERROR("mpp_h264_rtsp: cannot initialize recording directory\n");
        mpp_h264_rtsp_deinit(streamer);
        return -1;
    }
    free(extra_data);

    LOG_INFO("mpp_h264_rtsp: %dx%d@%d bitrate=%d stride=%dx%d\n",
            streamer->width,
            streamer->height,
            streamer->fps,
            streamer->bitrate,
            streamer->hor_stride,
            streamer->ver_stride);

    return 0;
}

/*
 * encode_one_packet
 * 从 MPP 编码器取一个 H.264 packet，并交给 RTSP/RTP 层发送。
 *
 * 参数:
 *   streamer MPP + RTSP 推流上下文。
 *
 * 返回值:
 *   0  表示取包流程完成；当前没有 packet 也返回 0。
 *  -1  表示 encode_get_packet 失败。
 */
static int encode_one_packet(mpp_h264_rtsp_t *streamer)
{
    MppPacket packet = NULL;
    int debug = mpp_h264_rtsp_take_debug_frame(streamer);
    MPP_RET ret = streamer->mpi->encode_get_packet(streamer->ctx, &packet);

    if (ret != MPP_OK) {
        streamer->encode_errors++;
        LOG_ERROR("mpp_h264_rtsp: encode_get_packet failed, ret=%d\n", ret);
        return -1;
    }

    if (!packet) {
        if (debug) {
            LOG_DEBUG("mpp_h264_rtsp: debug encode_get_packet returned no packet frames_in=%lu\n",
                    streamer->frames_in);
        }
        return 0;
    }

    void *pos = mpp_packet_get_pos(packet);
    size_t len = mpp_packet_get_length(packet);
    MppMeta packet_meta = mpp_packet_get_meta(packet);
    RK_S64 packet_pts = mpp_packet_get_pts(packet);
    RK_S32 output_intra = -1;

    if (packet_meta) {
        mpp_meta_get_s32(packet_meta, KEY_OUTPUT_INTRA, &output_intra);
    }

    if (debug) {
        LOG_DEBUG("mpp_h264_rtsp: debug encode_get_packet packet len=%zu pos=%p frames_in=%lu output_intra=%d\n",
                len,
                pos,
                streamer->frames_in,
                output_intra);
    }
    if (pos && len > 0) {
#ifdef DEBUG
        if (debug) {
            debug_h264_packet_nals((const uint8_t *)pos, len);
        }
#endif
        rtsp_h264_server_send_h264(&streamer->rtsp_server, pos, len);
        h264_recorder_push_video_timed(&streamer->recorder, pos, len,
                                       (int64_t)packet_pts);
        if (h264_recorder_take_idr_request(&streamer->recorder)) {
            mpp_h264_rtsp_request_idr(streamer);
            LOG_INFO("mpp_h264_rtsp: IDR requested for next MP4 segment\n");
        }
        streamer->packets_out++;
    }

    mpp_packet_deinit(&packet);
    return 0;
}

/*
 * copy_nv12_to_mpp_buffer
 * 将采集得到的 NV12 数据复制到 MPP buffer；必要时按 hor/ver stride 补齐。
 *
 * 参数:
 *   streamer 推流上下文，提供输入宽高、stride 和 MPP frame_size。
 *   dst      MPP 输入 buffer 的用户态地址。
 *   frame    原始 NV12 帧。函数只读取 frame，不接管 frame->data 所有权。
 *
 * 返回值:
 *   0  表示复制成功。
 *  -1  表示输入帧大小不足。
 */
static int copy_nv12_to_mpp_buffer(mpp_h264_rtsp_t *streamer,
                                   void *dst,
                                   const video_frame_t *frame)
{
    size_t compact_size = (size_t)streamer->width * (size_t)streamer->height * 3 / 2;

    if (frame->size >= streamer->frame_size) {
        memcpy(dst, frame->data, streamer->frame_size);
        return 0;
    }

    if (frame->size < compact_size) {
        LOG_ERROR("mpp_h264_rtsp: frame too small, got=%zu need_at_least=%zu\n",
                frame->size,
                compact_size);
        return -1;
    }

    memset(dst, 0, streamer->frame_size);

    const uint8_t *src_y = frame->data;
    const uint8_t *src_uv = frame->data + (size_t)streamer->width * (size_t)streamer->height;
    uint8_t *dst_y = (uint8_t *)dst;
    uint8_t *dst_uv = dst_y + (size_t)streamer->hor_stride * (size_t)streamer->ver_stride;

    for (int row = 0; row < streamer->height; row++) {
        memcpy(dst_y + (size_t)row * (size_t)streamer->hor_stride,
               src_y + (size_t)row * (size_t)streamer->width,
               (size_t)streamer->width);
    }

    for (int row = 0; row < streamer->height / 2; row++) {
        memcpy(dst_uv + (size_t)row * (size_t)streamer->hor_stride,
               src_uv + (size_t)row * (size_t)streamer->width,
               (size_t)streamer->width);
    }

    return 0;
}

/*
 * mpp_h264_rtsp_send_frame
 * 校验输入 NV12 帧，送入 MPP 编码器，并尝试取出一包 H.264 输出。
 *
 * 参数:
 *   streamer 已初始化的 MPP + RTSP 推流上下文。
 *   frame    要编码的 NV12 原始帧。函数只读取 frame，不接管 frame->data 所有权。
 *
 * 返回值:
 *   0  表示处理完成；没有播放客户端时会直接返回 0。
 *  -1  表示参数非法、输入格式不支持、buffer 申请失败或编码失败。
 */
int mpp_h264_rtsp_send_frame(mpp_h264_rtsp_t *streamer,
                             const video_frame_t *frame)
{
    if (!streamer || !frame || !frame->data || frame->size == 0) {
        return -1;
    }

#ifdef ENABLE_AUDIO_RECORDING
    stop_recording_if_av_state_mismatched(streamer);
#endif

    if (frame->pixelformat != V4L2_PIX_FMT_NV12) {
        LOG_ERROR("mpp_h264_rtsp: only NV12 input is supported\n");
        streamer->encode_errors++;
        return -1;
    }

    if (!rtsp_h264_server_has_playing_client(&streamer->rtsp_server) &&
        !h264_recorder_is_active(&streamer->recorder)) {
        return 0;
    }

    MppBuffer frame_buffer = NULL;
    MppFrame mpp_frame = NULL;
    MPP_RET ret;

    int restarted = mpp_h264_rtsp_take_restart_request(streamer);
    if (restarted) {
        reset_encoder_for_idr(streamer);
        LOG_INFO("mpp_h264_rtsp: stream restarted by HTTP control\n");
    }

    if (mpp_h264_rtsp_take_idr_request(streamer)) {
        if (restarted) {
            LOG_INFO("mpp_h264_rtsp: next frame after restart should be IDR\n");
        } else if (streamer->packets_out > 0) {
            reset_encoder_for_idr(streamer);
        } else {
            LOG_INFO("mpp_h264_rtsp: first encoded frame after PLAY should be IDR\n");
        }
    }

    ret = mpp_buffer_get(streamer->frame_group, &frame_buffer, streamer->frame_size);
    if (mpp_ret_ok(ret, "mpp_buffer_get") < 0) {
        streamer->encode_errors++;
        return -1;
    }

    void *dst = mpp_buffer_get_ptr(frame_buffer);
    if (copy_nv12_to_mpp_buffer(streamer, dst, frame) < 0) {
        mpp_buffer_put(frame_buffer);
        streamer->encode_errors++;
        return -1;
    }

    ret = mpp_frame_init(&mpp_frame);
    if (mpp_ret_ok(ret, "mpp_frame_init") < 0) {
        mpp_buffer_put(frame_buffer);
        streamer->encode_errors++;
        return -1;
    }

    mpp_frame_set_width(mpp_frame, streamer->width);
    mpp_frame_set_height(mpp_frame, streamer->height);
    mpp_frame_set_hor_stride(mpp_frame, streamer->hor_stride);
    mpp_frame_set_ver_stride(mpp_frame, streamer->ver_stride);
    mpp_frame_set_fmt(mpp_frame, MPP_FMT_YUV420SP);
    mpp_frame_set_buffer(mpp_frame, frame_buffer);
    mpp_frame_set_pts(mpp_frame,
                      frame->monotonic_timestamp_us > 0
                          ? (RK_S64)frame->monotonic_timestamp_us
                          : (RK_S64)frame->timestamp.tv_sec * 1000000LL +
                                (RK_S64)frame->timestamp.tv_usec);

    if (mpp_h264_rtsp_take_debug_frame(streamer)) {
        LOG_DEBUG("mpp_h264_rtsp: debug sending frame to encoder frames_in=%lu pts=%lld\n",
                streamer->frames_in + 1,
                (long long)(frame->monotonic_timestamp_us > 0
                    ? frame->monotonic_timestamp_us
                    : (int64_t)frame->timestamp.tv_sec * 1000000LL +
                          frame->timestamp.tv_usec));
    }

    ret = streamer->mpi->encode_put_frame(streamer->ctx, mpp_frame);
    mpp_frame_deinit(&mpp_frame);
    mpp_buffer_put(frame_buffer);

    if (mpp_ret_ok(ret, "encode_put_frame") < 0) {
        streamer->encode_errors++;
        return -1;
    }

    streamer->frames_in++;
    encode_one_packet(streamer);
    return 0;
}

/*
 * mpp_h264_rtsp_deinit
 * 按依赖顺序释放 RTSP 服务、编码配置、buffer group 和 MPP 上下文。
 *
 * 参数:
 *   streamer 要释放的 MPP + RTSP 推流上下文。传入 NULL 时函数直接返回。
 *
 * 返回值:
 *   无。
 */
void mpp_h264_rtsp_deinit(mpp_h264_rtsp_t *streamer)
{
    if (!streamer) {
        return;
    }

    rtsp_h264_server_deinit(&streamer->rtsp_server);
#ifdef ENABLE_AUDIO_RECORDING
    if (streamer->audio_enabled) {
        audio_capture_deinit(&streamer->audio_capture);
        streamer->audio_enabled = 0;
    }
#endif
    h264_recorder_deinit(&streamer->recorder);

    if (streamer->idr_mutex_initialized) {
        pthread_mutex_destroy(&streamer->idr_mutex);
        streamer->idr_mutex_initialized = 0;
    }
    if (streamer->record_mutex_initialized) {
        pthread_mutex_destroy(&streamer->record_mutex);
        streamer->record_mutex_initialized = 0;
    }

    deinit_encoder(streamer);
}

/*
 * mpp_h264_rtsp_frames_in
 * 返回累计送入编码器的帧数。
 *
 * 参数:
 *   streamer MPP + RTSP 推流上下文。
 *
 * 返回值:
 *   累计送入编码器的帧数；streamer 为 NULL 时返回 0。
 */
unsigned long mpp_h264_rtsp_frames_in(const mpp_h264_rtsp_t *streamer)
{
    return streamer ? streamer->frames_in : 0;
}

/*
 * mpp_h264_rtsp_packets_out
 * 返回编码器输出 packet 的累计数量。
 *
 * 参数:
 *   streamer MPP + RTSP 推流上下文。
 *
 * 返回值:
 *   累计输出的 H.264 packet 数；streamer 为 NULL 时返回 0。
 */
unsigned long mpp_h264_rtsp_packets_out(const mpp_h264_rtsp_t *streamer)
{
    return streamer ? streamer->packets_out : 0;
}

/*
 * mpp_h264_rtsp_encode_errors
 * 返回编码或输入格式错误次数。
 *
 * 参数:
 *   streamer MPP + RTSP 推流上下文。
 *
 * 返回值:
 *   编码或输入格式错误累计次数；streamer 为 NULL 时返回 0。
 */
unsigned long mpp_h264_rtsp_encode_errors(const mpp_h264_rtsp_t *streamer)
{
    return streamer ? streamer->encode_errors : 0;
}

/*
 * mpp_h264_rtsp_rtp_packets_sent
 * 透传底层 RTSP 服务的 RTP 发包统计。
 *
 * 参数:
 *   streamer MPP + RTSP 推流上下文。
 *
 * 返回值:
 *   底层 RTSP 服务累计发送的 RTP 包数；streamer 为 NULL 时返回 0。
 */
unsigned long mpp_h264_rtsp_rtp_packets_sent(const mpp_h264_rtsp_t *streamer)
{
    return streamer ? rtsp_h264_server_rtp_packets_sent(&streamer->rtsp_server) : 0;
}

int mpp_h264_rtsp_clients_snapshot(mpp_h264_rtsp_t *streamer,
                                   rtsp_h264_clients_snapshot_t *snapshot)
{
    if (!streamer) return -1;
    return rtsp_h264_server_clients_snapshot(&streamer->rtsp_server, snapshot);
}

int mpp_h264_rtsp_disconnect_client(mpp_h264_rtsp_t *streamer,
                                    const char *session_id)
{
    if (!streamer) return -1;
    return rtsp_h264_server_disconnect_client(&streamer->rtsp_server, session_id);
}
