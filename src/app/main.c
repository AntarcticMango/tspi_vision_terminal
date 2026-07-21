/*
 * main.c
 * 项目总入口，负责把采集、推流、统一统计和 HTTP 控制模块串成完整链路。
 *
 * 整体思路：
 * 1. 解析命令行参数，得到摄像头、UDP、RTSP 和 HTTP 配置。
 * 2. 创建 frame_queue，作为采集线程和主线程之间的缓冲。
 * 3. 初始化 V4L2 摄像头模块，采集线程后续会不断往队列里放帧。
 * 4. 按参数可选初始化 UDP 原始帧输出或 MPP H.264 + RTSP 输出。
 * 5. 初始化线程安全的统一 stats、JPEG 预览线程，并按编译选项启动 HTTP 控制线程。
 * 6. 主线程循环消费帧、驱动输出模块，并按 2 FPS 向预览存储投递最新帧。
 * 7. HTTP 线程通过 GET /status 读取 stats，通过 GET /snapshot.jpg 返回预览，
 *    并允许在未录像时切换受控保存目录（默认自动优先外置 SD 卡）。
 * 8. 收到 Ctrl+C 或停止信号后，依次停止 HTTP、采集和输出模块并释放资源。

   基础命令：
  ./build/rk_capture_demo /dev/video0 1280 720 30

  带 RTSP 推流 + 录像（推荐）：
  ./build/rk_capture_demo /dev/video0 1280 720 30 --rtsp --rtsp-port 8554 --rtsp-path live --rtsp-bitrate 4000000 --http-port 8080

  带 UDP 推流：
  ./build/rk_capture_demo /dev/video0 1280 720 30 --udp 192.168.1.10 5000
 */

#include <errno.h>
#include <limits.h>
#include <signal.h>
#include "common/utils.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "common/app_stats.h"
#include "capture/camera_capture.h"
#include "capture/camera_controls.h"
#include "capture/frame_queue.h"
#include "common/logger.h"
#include "streaming/udp_streamer.h"

#ifdef ENABLE_JPEG_PREVIEW
#include "preview/jpeg_preview.h"
#include "preview/preview_frame_store.h"
#endif

#ifdef ENABLE_HTTP_CONTROL
#include "server/http_control_server.h"
#endif

#ifdef ENABLE_MPP_RTSP
#include "streaming/mpp_h264_rtsp.h"
#include "recording/recording_storage.h"
#endif

/* =========================
 * 进程控制与通用小工具
 * ========================= */

/*
 * g_running
 * 主循环运行标志。信号处理函数只修改 sig_atomic_t，避免在信号上下文里做复杂工作。
 */
static volatile sig_atomic_t g_running = 1;

/*
 * on_signal
 * 捕获 SIGINT/SIGTERM，把主循环退出标志置 0。
 *
 * 参数:
 *   signo 收到的信号编号，本函数不区分具体信号。
 *
 * 返回值:
 *   无。
 */
static void on_signal(int signo)
{
    (void)signo;
    g_running = 0;
}

#ifdef ENABLE_MPP_RTSP
static recording_storage_guard_t recording_storage_guard =
    RECORDING_STORAGE_GUARD_INITIALIZER;

static int validate_recording_storage(const char *directory, void *opaque)
{
    (void)opaque;
    return recording_storage_validate_directory(directory);
}

static int validate_pinned_recording_storage(const char *directory,
                                             void *opaque)
{
    (void)opaque;
    return recording_storage_guard_validate(&recording_storage_guard,
                                            directory);
}
#endif

#ifdef ENABLE_HTTP_CONTROL
static int http_camera_controls_snapshot(
    void *opaque, camera_controls_snapshot_t *snapshot)
{
    return camera_controls_snapshot((camera_controls_t *)opaque, snapshot);
}

static int http_camera_control_update(
    void *opaque, const camera_control_update_t *update)
{
    return camera_controls_update((camera_controls_t *)opaque, update);
}
#endif

#if defined(ENABLE_HTTP_CONTROL) && defined(ENABLE_MPP_RTSP)
typedef struct http_media_control_context {
    mpp_h264_rtsp_t *streamer;
    app_stats_t *stats;
    /* auto/sdcard/userdata/local；空字符串表示命令行自定义路径。 */
    char recording_target_id[16];
    char storage_policy_path[RECORDING_STORAGE_PATH_MAX];
} http_media_control_context_t;

static void sync_recording_stats(http_media_control_context_t *context)
{
    h264_recorder_snapshot_t snapshot;
    mpp_h264_rtsp_record_snapshot(context->streamer, &snapshot);
    app_stats_update_recording(context->stats, snapshot.active,
                               snapshot.bytes_written, snapshot.packets_written,
                               snapshot.packets_dropped, snapshot.files_completed,
                               snapshot.write_errors, snapshot.waiting_for_idr,
                               snapshot.segment_duration_seconds,
                               snapshot.directory, snapshot.current_path);
#ifdef ENABLE_AUDIO_RECORDING
    {
        audio_capture_snapshot_t audio;
        mpp_h264_rtsp_audio_snapshot(context->streamer, &audio);
        app_stats_update_audio(
            context->stats, audio.enabled, audio.connected, audio.capturing,
            audio.sample_rate, audio.channels, audio.bitrate,
            audio.pcm_frames, audio.aac_packets, audio.aac_bytes,
            audio.xruns, audio.read_errors, audio.encode_errors,
            audio.device, audio.last_error);
        app_stats_update_audio_rtp(
            context->stats,
            mpp_h264_rtsp_audio_rtp_packets_sent(context->streamer),
            mpp_h264_rtsp_audio_rtp_bytes_sent(context->streamer),
            mpp_h264_rtsp_audio_rtp_dropped(context->streamer));
    }
#endif
}

static int http_request_idr(void *opaque)
{
    http_media_control_context_t *context = opaque;
    return mpp_h264_rtsp_request_idr(context->streamer);
}

static int http_start_recording(void *opaque)
{
    http_media_control_context_t *context = opaque;
    h264_recorder_snapshot_t snapshot;
    char directory[RECORDING_STORAGE_PATH_MAX];
    int ret;

    mpp_h264_rtsp_record_snapshot(context->streamer, &snapshot);
    if (snapshot.active) return 0;
    recording_storage_guard_reset(&recording_storage_guard);
    /* 热插拔后在真正开始录像前重新解析受管目标。 */
    if (context->recording_target_id[0]) {
        ret = recording_storage_resolve(context->recording_target_id,
                                        directory, sizeof(directory));
        if (ret < 0 ||
            mpp_h264_rtsp_set_record_directory(context->streamer,
                                               directory) < 0) {
            LOG_ERROR("recording: selected storage target is unavailable: %s\n",
                      context->recording_target_id);
            return -1;
        }
    }
    mpp_h264_rtsp_record_snapshot(context->streamer, &snapshot);
    if (recording_storage_validate_directory(snapshot.directory) < 0) {
        LOG_ERROR("recording: storage is no longer mounted or writable: %s\n",
                  snapshot.directory);
        return -1;
    }
    ret = mpp_h264_rtsp_record_start(context->streamer);
    sync_recording_stats(context);
    return ret;
}

static int http_stop_recording(void *opaque)
{
    http_media_control_context_t *context = opaque;
    int ret = mpp_h264_rtsp_record_stop(context->streamer);
    sync_recording_stats(context);
    return ret;
}

static int http_restart_stream(void *opaque)
{
    http_media_control_context_t *context = opaque;
    return mpp_h264_rtsp_request_restart(context->streamer);
}

static int http_clients_snapshot(void *opaque,
                                 rtsp_h264_clients_snapshot_t *snapshot)
{
    http_media_control_context_t *context = opaque;
    return mpp_h264_rtsp_clients_snapshot(context->streamer, snapshot);
}

static int http_disconnect_rtsp_client(void *opaque, const char *session_id)
{
    http_media_control_context_t *context = opaque;
    return mpp_h264_rtsp_disconnect_client(context->streamer, session_id);
}

static int http_set_record_directory(void *opaque, const char *target_id)
{
    http_media_control_context_t *context = opaque;
    h264_recorder_snapshot_t snapshot;
    char directory[RECORDING_STORAGE_PATH_MAX];
    mpp_h264_rtsp_record_snapshot(context->streamer, &snapshot);
    if (snapshot.active) return HTTP_RECORD_DIRECTORY_BUSY;
    int result = recording_storage_resolve(target_id, directory, sizeof(directory));
    if (result == RECORDING_STORAGE_UNKNOWN) {
        return HTTP_RECORD_DIRECTORY_UNKNOWN;
    }
    if (result == RECORDING_STORAGE_UNAVAILABLE) {
        return HTTP_RECORD_DIRECTORY_UNAVAILABLE;
    }
    if (result < 0) return HTTP_RECORD_DIRECTORY_UNAVAILABLE;

    recording_storage_guard_reset(&recording_storage_guard);
    result = mpp_h264_rtsp_set_record_directory(context->streamer, directory);
    if (result == H264_RECORDER_BUSY) return HTTP_RECORD_DIRECTORY_BUSY;
    if (result < 0) return HTTP_RECORD_DIRECTORY_UNAVAILABLE;
    snprintf(context->recording_target_id,
             sizeof(context->recording_target_id), "%s", target_id);
    sync_recording_stats(context);
    return 0;
}

static int http_storage_snapshot(void *opaque, http_storage_status_t *status)
{
    http_media_control_context_t *context = opaque;
    recording_storage_status_t storage;
    recording_storage_status_t recording_storage;
    h264_recorder_snapshot_t recorder;
    int result = recording_storage_sdcard_snapshot(&storage);
    if (!status) return -1;
    memset(status, 0, sizeof(*status));
    mpp_h264_rtsp_record_snapshot(context->streamer, &recorder);
    status->full_policy = recorder.full_policy;
    status->minimum_free_bytes = recorder.minimum_free_bytes;
    status->stopped_by_space = recorder.stopped_by_space;
    if (result > 0) {
        status->mounted = storage.mounted;
        snprintf(status->mount_point, sizeof(status->mount_point), "%s",
                 storage.mount_point);
    }
    if (recording_storage_path_snapshot(recorder.directory,
                                        &recording_storage) > 0) {
        status->total_bytes = recording_storage.total_bytes;
        status->available_bytes = recording_storage.available_bytes;
        snprintf(status->recording_location,
                 sizeof(status->recording_location), "%s",
                 recorder.directory);
    }
    return 1;
}

static int http_set_storage_policy(void *opaque, int full_policy,
                                   uint64_t minimum_free_bytes)
{
    http_media_control_context_t *context = opaque;
    recording_storage_policy_config_t config = {
        .full_policy = full_policy,
        .minimum_free_bytes = minimum_free_bytes,
    };
    if (recording_storage_policy_save(context->storage_policy_path,
                                      &config) < 0) {
        LOG_ERROR("recording: cannot persist storage policy to %s: %s\n",
                  context->storage_policy_path, strerror(errno));
        return -1;
    }
    return mpp_h264_rtsp_set_storage_policy(context->streamer, full_policy,
                                            minimum_free_bytes);
}

static int http_eject_storage(void *opaque)
{
    http_media_control_context_t *context = opaque;
    h264_recorder_snapshot_t snapshot;
    char mount_point[RECORDING_STORAGE_PATH_MAX];

    mpp_h264_rtsp_record_snapshot(context->streamer, &snapshot);
    if (snapshot.active) return HTTP_STORAGE_BUSY;
    if (recording_storage_eject_sdcard(mount_point,
                                       sizeof(mount_point)) < 0) {
        LOG_ERROR("recording: failed to safely eject SD card: %s\n",
                  errno ? strerror(errno) : "not mounted");
        return HTTP_STORAGE_UNAVAILABLE;
    }
    LOG_INFO("recording: safely ejected SD card at %s\n", mount_point);
    return 0;
}
#endif

/*
 * usage
 * 打印命令行参数说明，是用户运行 ./rk_capture_demo -h 时看到的帮助信息。
 *
 * 参数:
 *   prog 程序名，通常来自 argv[0]。
 *
 * 返回值:
 *   无。
 */
static void usage(const char *prog)
{
    fprintf(stderr, "Usage: %s [device] [width] [height] [fps] [options]\n", prog);
    fprintf(stderr, "Example:\n");
    fprintf(stderr, "  %s /dev/video0 1280 720 30\n", prog);
    fprintf(stderr, "  %s /dev/video0 1280 720 30 --udp 192.168.1.10 5000\n", prog);
    fprintf(stderr, "  %s /dev/video0 1280 720 30 --rtsp --rtsp-port 8554 --rtsp-path live --rtsp-bitrate 4000000\n", prog);
    fprintf(stderr, "\n");
    fprintf(stderr, "UDP output sends raw captured frames with a small fragment header.\n");
    fprintf(stderr, "RTSP output encodes NV12 frames to H.264 with Rockchip MPP.\n");
    fprintf(stderr, "Options:\n");
    fprintf(stderr, "  --udp <ip> <port>          Enable raw UDP frame output\n");
    fprintf(stderr, "  --rtsp                     Enable MPP H.264 RTSP output\n");
    fprintf(stderr, "  --rtsp-port <port>         RTSP listen port, default 8554\n");
    fprintf(stderr, "  --rtsp-path <path>         RTSP path, default live\n");
    fprintf(stderr, "  --rtsp-bitrate <bps>       H.264 bitrate, default 4000000\n");
    fprintf(stderr, "  --http-port <port>         HTTP control port, default 8080\n");
    fprintf(stderr, "  --record-dir <directory>   MP4 directory; default auto uses verified external SD only\n");
    fprintf(stderr, "  --audio                    Record AAC-LC audio from an ALSA capture device\n");
    fprintf(stderr, "  --audio-device <name>      ALSA device, default hw:CARD=Device,DEV=0\n");
    fprintf(stderr, "  --audio-rate <hz>          Audio sample rate, default 48000\n");
    fprintf(stderr, "  --audio-channels <count>   Audio channels, currently mono only\n");
    fprintf(stderr, "  --audio-bitrate <bps>      AAC bitrate, default 64000\n");
    fprintf(stderr, "  --camera-control-device <device>  V4L2 control node; defaults to capture device\n");
    fprintf(stderr, "  --exposure-mode <auto|manual>     Exposure mode\n");
    fprintf(stderr, "  --exposure <value>                 Manual exposure value in driver units\n");
    fprintf(stderr, "  --gain-mode <auto|manual>          Gain mode\n");
    fprintf(stderr, "  --gain <value>                     Manual gain value in driver units\n");
    fprintf(stderr, "  --wb-mode <auto|manual>            White-balance mode\n");
    fprintf(stderr, "  --wb-temperature <value>           Manual white-balance temperature\n");
    fprintf(stderr, "  --red-balance <value>               Manual red balance (paired with blue)\n");
    fprintf(stderr, "  --blue-balance <value>              Manual blue balance (paired with red)\n");
    fprintf(stderr, "Legacy UDP form is still accepted: %s [device] [width] [height] [fps] <ip> <port>\n", prog);
}

/* =========================
 * 命令行参数解析
 * ========================= */

/*
 * app_config_t
 * main 运行参数集合。把命令行解析结果集中到一个结构里，避免主流程散落大量 argv 判断。
 */
typedef struct app_config {
    /* 摄像头采集参数。 */
    const char *dev_name;
    int width;
    int height;
    int fps;
    /* 独立 V4L2 sensor/control node 及显式启动控制。 */
    const char *camera_control_device;
    camera_control_profile_t camera_control_profile;

    /* UDP 原始帧推流参数；udp_host 为 NULL 表示不启用。 */
    const char *udp_host;
    int udp_port;

    /* RTSP H.264 推流参数；rtsp_requested 为 1 表示用户请求启用。 */
    int rtsp_requested;
    int rtsp_port;
    int rtsp_bitrate;
    const char *rtsp_path;

    /* HTTP 状态与控制服务监听端口；编译启用时默认监听 8080。 */
    int http_port;
    const char *record_dir;
    int audio_requested;
    const char *audio_device;
    int audio_rate;
    int audio_channels;
    int audio_bitrate;
} app_config_t;

/*
 * app_config_set_defaults
 * 设置所有运行参数默认值；后续命令行解析只覆盖用户显式传入的字段。
 *
 * 参数:
 *   cfg 要初始化的运行配置结构。
 *
 * 返回值:
 *   无。
 */
static void app_config_set_defaults(app_config_t *cfg)
{
    memset(cfg, 0, sizeof(*cfg));
    cfg->dev_name = "/dev/video0";
    cfg->width = 1280;
    cfg->height = 720;
    cfg->fps = 30;
    cfg->rtsp_port = 8554;
    cfg->rtsp_bitrate = 4000000;
    cfg->rtsp_path = "live";
    cfg->http_port = 8080;
    cfg->record_dir = NULL;
    cfg->audio_device = "hw:CARD=Device,DEV=0";
    cfg->audio_rate = 48000;
    cfg->audio_channels = 1;
    cfg->audio_bitrate = 64000;
}

static int parse_camera_control_mode(const char *value,
                                     camera_control_mode_t *mode)
{
    if (!value || !mode) return -1;
    if (strcmp(value, "auto") == 0) {
        *mode = CAMERA_CONTROL_MODE_AUTO;
        return 0;
    }
    if (strcmp(value, "manual") == 0) {
        *mode = CAMERA_CONTROL_MODE_MANUAL;
        return 0;
    }
    return -1;
}

static int parse_camera_control_value(const char *text, int64_t *value)
{
    char *end = NULL;
    long long parsed;
    if (!text || !value || !text[0]) return -1;
    errno = 0;
    parsed = strtoll(text, &end, 10);
    if (errno || !end || *end != '\0') return -1;
    *value = (int64_t)parsed;
    return 0;
}

static int parse_positive_int(const char *text, int *value)
{
    char *end = NULL;
    long parsed;
    if (!text || !value || !text[0]) return -1;
    errno = 0;
    parsed = strtol(text, &end, 10);
    if (errno || !end || *end != '\0' || parsed <= 0 || parsed > INT_MAX) {
        return -1;
    }
    *value = (int)parsed;
    return 0;
}

static int normalize_camera_control_profile(camera_control_profile_t *profile)
{
    int has_red;
    int has_blue;
    if (!profile) return -1;
    if (profile->mask & CAMERA_CONTROL_PROFILE_EXPOSURE_VALUE) {
        if (!(profile->mask & CAMERA_CONTROL_PROFILE_EXPOSURE_MODE)) {
            profile->exposure_mode = CAMERA_CONTROL_MODE_MANUAL;
            profile->mask |= CAMERA_CONTROL_PROFILE_EXPOSURE_MODE;
        } else if (profile->exposure_mode == CAMERA_CONTROL_MODE_AUTO) {
            return -1;
        }
    }
    if (profile->mask & CAMERA_CONTROL_PROFILE_GAIN_VALUE) {
        if (!(profile->mask & CAMERA_CONTROL_PROFILE_GAIN_MODE)) {
            profile->gain_mode = CAMERA_CONTROL_MODE_MANUAL;
            profile->mask |= CAMERA_CONTROL_PROFILE_GAIN_MODE;
        } else if (profile->gain_mode == CAMERA_CONTROL_MODE_AUTO) {
            return -1;
        }
    }
    has_red = !!(profile->mask & CAMERA_CONTROL_PROFILE_RED_BALANCE);
    has_blue = !!(profile->mask & CAMERA_CONTROL_PROFILE_BLUE_BALANCE);
    if (has_red != has_blue ||
        ((profile->mask & CAMERA_CONTROL_PROFILE_WHITE_BALANCE_VALUE) &&
         has_red)) {
        return -1;
    }
    if (profile->mask & (CAMERA_CONTROL_PROFILE_WHITE_BALANCE_VALUE |
                         CAMERA_CONTROL_PROFILE_RED_BALANCE |
                         CAMERA_CONTROL_PROFILE_BLUE_BALANCE)) {
        if (!(profile->mask & CAMERA_CONTROL_PROFILE_WHITE_BALANCE_MODE)) {
            profile->white_balance_mode = CAMERA_CONTROL_MODE_MANUAL;
            profile->mask |= CAMERA_CONTROL_PROFILE_WHITE_BALANCE_MODE;
        } else if (profile->white_balance_mode == CAMERA_CONTROL_MODE_AUTO) {
            return -1;
        }
    }
    return 0;
}

static void log_camera_controls(camera_controls_t *controls)
{
    camera_controls_snapshot_t snapshot;
    size_t supported = 0;
    if (camera_controls_snapshot(controls, &snapshot) < 0) {
        LOG_WARN("camera_controls: cannot query capabilities on %s\n",
                 controls->device_name);
        return;
    }
    for (size_t i = 0; i < snapshot.control_count; i++) {
        const camera_control_info_t *info = &snapshot.controls[i];
        if (!info->supported) continue;
        supported++;
        LOG_INFO("camera_control: %s cid=0x%08x range=%lld..%lld "
                 "step=%llu current=%s%lld%s\n",
                 info->key, info->v4l2_id,
                 (long long)info->minimum, (long long)info->maximum,
                 (unsigned long long)info->step,
                 info->current_valid ? "" : "unavailable(",
                 (long long)info->current_value,
                 info->current_valid ? "" : ")");
    }
    LOG_INFO("camera_controls: node=%s supported=%zu/%zu\n",
             snapshot.device_name, supported, snapshot.control_count);
}

/*
 * parse_named_options
 * 解析 --udp、--rtsp、--http-port 等命名选项。
 *
 * start 是第一个待解析 argv 下标；旧版 UDP 位置参数由 parse_args 先处理掉。
 * 这个函数只负责把字符串参数写入 app_config_t，不初始化任何硬件或网络资源。
 *
 * 参数:
 *   cfg   输出配置，解析结果会写入这里。
 *   argc  命令行参数数量。
 *   argv  命令行参数数组。
 *   start 从 argv[start] 开始解析命名选项。
 *
 * 返回值:
 *   0  表示解析成功。
 *  -1  表示参数缺失或遇到未知选项。
 */
static int parse_named_options(app_config_t *cfg, int argc, char *argv[], int start)
{
    int i = start;

    while (i < argc) {
        if (strcmp(argv[i], "--udp") == 0) {
            if (i + 2 >= argc) {
                return -1;
            }
            cfg->udp_host = argv[i + 1];
            cfg->udp_port = atoi(argv[i + 2]);
            i += 3;
        } else if (strcmp(argv[i], "--rtsp") == 0) {
            cfg->rtsp_requested = 1;
            i++;
        } else if (strcmp(argv[i], "--rtsp-port") == 0) {
            if (i + 1 >= argc) {
                return -1;
            }
            cfg->rtsp_port = atoi(argv[i + 1]);
            i += 2;
        } else if (strcmp(argv[i], "--rtsp-path") == 0) {
            if (i + 1 >= argc) {
                return -1;
            }
            cfg->rtsp_path = argv[i + 1];
            i += 2;
        } else if (strcmp(argv[i], "--rtsp-bitrate") == 0) {
            if (i + 1 >= argc) {
                return -1;
            }
            cfg->rtsp_bitrate = atoi(argv[i + 1]);
            i += 2;
        } else if (strcmp(argv[i], "--http-port") == 0) {
            if (i + 1 >= argc) {
                return -1;
            }
            cfg->http_port = atoi(argv[i + 1]);
            i += 2;
        } else if (strcmp(argv[i], "--record-dir") == 0) {
            if (i + 1 >= argc) {
                return -1;
            }
            cfg->record_dir = argv[i + 1];
            i += 2;
        } else if (strcmp(argv[i], "--audio") == 0) {
            cfg->audio_requested = 1;
            i++;
        } else if (strcmp(argv[i], "--audio-device") == 0) {
            if (i + 1 >= argc || !argv[i + 1][0]) return -1;
            cfg->audio_device = argv[i + 1];
            cfg->audio_requested = 1;
            i += 2;
        } else if (strcmp(argv[i], "--audio-rate") == 0) {
            if (i + 1 >= argc ||
                parse_positive_int(argv[i + 1], &cfg->audio_rate) < 0) {
                return -1;
            }
            cfg->audio_requested = 1;
            i += 2;
        } else if (strcmp(argv[i], "--audio-channels") == 0) {
            if (i + 1 >= argc ||
                parse_positive_int(argv[i + 1], &cfg->audio_channels) < 0) {
                return -1;
            }
            cfg->audio_requested = 1;
            i += 2;
        } else if (strcmp(argv[i], "--audio-bitrate") == 0) {
            if (i + 1 >= argc ||
                parse_positive_int(argv[i + 1], &cfg->audio_bitrate) < 0) {
                return -1;
            }
            cfg->audio_requested = 1;
            i += 2;
        } else if (strcmp(argv[i], "--camera-control-device") == 0) {
            if (i + 1 >= argc) return -1;
            cfg->camera_control_device = argv[i + 1];
            i += 2;
        } else if (strcmp(argv[i], "--exposure-mode") == 0) {
            if (i + 1 >= argc ||
                parse_camera_control_mode(argv[i + 1],
                    &cfg->camera_control_profile.exposure_mode) < 0) {
                return -1;
            }
            cfg->camera_control_profile.mask |=
                CAMERA_CONTROL_PROFILE_EXPOSURE_MODE;
            i += 2;
        } else if (strcmp(argv[i], "--exposure") == 0) {
            if (i + 1 >= argc ||
                parse_camera_control_value(argv[i + 1],
                    &cfg->camera_control_profile.exposure) < 0) {
                return -1;
            }
            cfg->camera_control_profile.mask |=
                CAMERA_CONTROL_PROFILE_EXPOSURE_VALUE;
            i += 2;
        } else if (strcmp(argv[i], "--gain-mode") == 0) {
            if (i + 1 >= argc ||
                parse_camera_control_mode(argv[i + 1],
                    &cfg->camera_control_profile.gain_mode) < 0) {
                return -1;
            }
            cfg->camera_control_profile.mask |=
                CAMERA_CONTROL_PROFILE_GAIN_MODE;
            i += 2;
        } else if (strcmp(argv[i], "--gain") == 0) {
            if (i + 1 >= argc ||
                parse_camera_control_value(argv[i + 1],
                    &cfg->camera_control_profile.gain) < 0) {
                return -1;
            }
            cfg->camera_control_profile.mask |=
                CAMERA_CONTROL_PROFILE_GAIN_VALUE;
            i += 2;
        } else if (strcmp(argv[i], "--wb-mode") == 0) {
            if (i + 1 >= argc ||
                parse_camera_control_mode(argv[i + 1],
                    &cfg->camera_control_profile.white_balance_mode) < 0) {
                return -1;
            }
            cfg->camera_control_profile.mask |=
                CAMERA_CONTROL_PROFILE_WHITE_BALANCE_MODE;
            i += 2;
        } else if (strcmp(argv[i], "--wb-temperature") == 0) {
            if (i + 1 >= argc ||
                parse_camera_control_value(argv[i + 1],
                    &cfg->camera_control_profile.white_balance_temperature) < 0) {
                return -1;
            }
            cfg->camera_control_profile.mask |=
                CAMERA_CONTROL_PROFILE_WHITE_BALANCE_VALUE;
            i += 2;
        } else if (strcmp(argv[i], "--red-balance") == 0) {
            if (i + 1 >= argc ||
                parse_camera_control_value(argv[i + 1],
                    &cfg->camera_control_profile.red_balance) < 0) {
                return -1;
            }
            cfg->camera_control_profile.mask |=
                CAMERA_CONTROL_PROFILE_RED_BALANCE;
            i += 2;
        } else if (strcmp(argv[i], "--blue-balance") == 0) {
            if (i + 1 >= argc ||
                parse_camera_control_value(argv[i + 1],
                    &cfg->camera_control_profile.blue_balance) < 0) {
                return -1;
            }
            cfg->camera_control_profile.mask |=
                CAMERA_CONTROL_PROFILE_BLUE_BALANCE;
            i += 2;
        } else {
            return -1;
        }
    }

    return 0;
}

/*
 * parse_args
 * 解析固定位置参数、旧版 UDP 位置参数和现代命名选项。
 *
 * 这里是命令行兼容逻辑的唯一入口，main 只使用最终得到的 app_config_t。
 * 返回 1 表示只打印帮助，0 表示解析成功，-1 表示参数错误。
 *
 * 参数:
 *   argc 命令行参数数量。
 *   argv 命令行参数数组。
 *   cfg  输出配置，解析成功后保存最终运行参数。
 *
 * 返回值:
 *   1  表示用户请求帮助。
 *   0  表示解析成功。
 *  -1  表示参数错误。
 */
static int parse_args(int argc, char *argv[], app_config_t *cfg)
{
    int index = 1;

    app_config_set_defaults(cfg);

    if (argc == 2 &&
        (strcmp(argv[1], "-h") == 0 || strcmp(argv[1], "--help") == 0)) {
        return 1;
    }

    if (index < argc && argv[index][0] != '-') {
        cfg->dev_name = argv[index++];
    }
    if (index < argc && argv[index][0] != '-') {
        if (index + 1 >= argc || argv[index + 1][0] == '-' ||
            parse_positive_int(argv[index], &cfg->width) < 0 ||
            parse_positive_int(argv[index + 1], &cfg->height) < 0) {
            return -1;
        }
        index += 2;
    }
    if (index < argc && argv[index][0] != '-') {
        if (parse_positive_int(argv[index], &cfg->fps) < 0) return -1;
        index++;
    }

    /*
     * 兼容旧用法：
     * ./rk_capture_demo /dev/video0 1280 720 30 192.168.1.10 5000
     */
    if (index < argc && argv[index][0] != '-') {
        if (index + 1 >= argc || argv[index + 1][0] == '-' ||
            parse_positive_int(argv[index + 1], &cfg->udp_port) < 0) {
            return -1;
        }
        cfg->udp_host = argv[index];
        index += 2;
    }

    if (parse_named_options(cfg, argc, argv, index) < 0) return -1;
    if (cfg->audio_channels != 1 || cfg->audio_rate < 8000 ||
        cfg->audio_rate > 65535) return -1;
    return normalize_camera_control_profile(&cfg->camera_control_profile);
}

/* =========================
 * 程序主流程
 * ========================= */

/*
 * main
 * Demo 入口，按“解析参数 -> 初始化媒体模块 -> 初始化 stats/HTTP ->
 * 启动采集 -> 消费帧并更新状态 -> 清理资源”的顺序执行。
 *
 * 这个函数不直接操作 V4L2 细节、队列锁或 RTP 封包细节，而是调用各模块提供的接口。
 *
 * 参数:
 *   argc 命令行参数数量。
 *   argv 命令行参数数组。
 *
 * 返回值:
 *   0  表示正常退出。
 *  -1  表示参数错误或初始化/运行失败。
 */
int main(int argc, char *argv[])
{
    /* 1. 解析运行参数。 */
    app_config_t args;
    int parse_ret = parse_args(argc, argv, &args);

    if (parse_ret > 0) {
        usage(argv[0]);
        return 0;
    }
    if (parse_ret < 0) {
        usage(argv[0]);
        return -1;
    }

#ifdef ENABLE_MPP_RTSP
    char automatic_record_directory[RECORDING_STORAGE_PATH_MAX];
#ifdef ENABLE_HTTP_CONTROL
    const char *initial_record_target = args.record_dir ? "" : "auto";
#endif
    if (args.rtsp_requested && !args.record_dir) {
        if (recording_storage_resolve("auto", automatic_record_directory,
                                      sizeof(automatic_record_directory)) < 0) {
            snprintf(automatic_record_directory,
                     sizeof(automatic_record_directory),
                     "/media/sdcard0/recordings");
            LOG_WARN("recording: no verified external SD is mounted; "
                     "recording remains disabled until one is available\n");
        } else {
            LOG_INFO("recording: auto-selected directory %s\n",
                    automatic_record_directory);
        }
        args.record_dir = automatic_record_directory;
    }
#endif

    /*
     * RTSP 依赖 Rockchip MPP。若编译时没有 ENABLE_MPP_RTSP，
     * 这里提前拒绝运行期的 --rtsp 请求，避免后面出现未定义资源。
     */
#ifndef ENABLE_MPP_RTSP
    if (args.rtsp_requested) {
        LOG_ERROR("error: RTSP output is not built. Rebuild with: make ENABLE_MPP_RTSP=1\n");
        return -1;
    }
    (void)args.rtsp_port;
    (void)args.rtsp_bitrate;
    (void)args.rtsp_path;
    (void)args.record_dir;
#endif

#ifndef ENABLE_AUDIO_RECORDING
    if (args.audio_requested) {
        LOG_ERROR("error: audio recording is not built. Rebuild with: make ENABLE_MPP_RTSP=1 ENABLE_AUDIO_RECORDING=1\n");
        return -1;
    }
#endif
    if (args.audio_requested && !args.rtsp_requested) {
        LOG_ERROR("error: --audio currently requires --rtsp for MPP H.264 encoding\n");
        return -1;
    }

    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);

    if (args.http_port <= 0 || args.http_port > 65535) {
        LOG_ERROR("error: HTTP port must be between 1 and 65535\n");
        return -1;
    }

    /* 2. 创建帧队列：camera_capture 生产帧，main 消费帧。 */
    /* 帧队列连接采集线程和主线程，容量 8 表示最多缓存 8 帧。 */
    frame_queue_t *queue = NULL;
    if (frame_queue_create(&queue, 8) < 0) {
        LOG_ERROR("frame_queue_create failed\n");
        return -1;
    }

    camera_context_t camera;
    camera_controls_t camera_controls = CAMERA_CONTROLS_INITIALIZER;
    camera_config_t cfg = {
        .dev_name = args.dev_name,
        .width = args.width,
        .height = args.height,
        .fps = args.fps,
        .buffer_count = CAMERA_DEFAULT_BUFFER_COUNT,
        .frame_queue = queue,
    };

    /* 3. 初始化摄像头采集模块，但此时还没有开始 STREAMON。 */
    /* 初始化摄像头；失败时只需要释放已经创建好的队列。 */
    if (camera_init(&camera, &cfg) < 0) {
        LOG_ERROR("camera_init failed\n");
        frame_queue_destroy(queue);
        return -1;
    }

    /*
     * 控制节点拥有独立 fd，不依赖 camera_context/frame_queue。格式初始化完成后
     * 再查询范围，避免部分驱动在 S_FMT 时重置或改变控制能力。
     */
    {
        const char *control_device = args.camera_control_device
                                         ? args.camera_control_device
                                         : args.dev_name;
        int controls_required = args.camera_control_device != NULL ||
                                args.camera_control_profile.mask != 0;
        int result = camera_controls_init(&camera_controls, control_device);
        if (result < 0) {
            LOG_WARN("camera_controls: cannot open %s: %s\n", control_device,
                     camera_control_result_string(result));
            if (controls_required) {
                camera_deinit(&camera);
                frame_queue_destroy(queue);
                return -1;
            }
        } else {
            if (args.camera_control_profile.mask &&
                (result = camera_controls_apply_profile(
                     &camera_controls, &args.camera_control_profile)) < 0) {
                LOG_ERROR("camera_controls: startup profile rejected: %s\n",
                          camera_control_result_string(result));
                camera_controls_deinit(&camera_controls);
                camera_deinit(&camera);
                frame_queue_destroy(queue);
                return -1;
            }
            log_camera_controls(&camera_controls);
        }
    }

#ifdef ENABLE_JPEG_PREVIEW
    preview_frame_store_t preview_store;
    jpeg_preview_t jpeg_preview;
    jpeg_preview_config_t preview_cfg = {
        .source_width = camera.width,
        .source_height = camera.height,
        .max_width = 640,
        .max_height = 360,
        .fps = 2,
        .quality = 75,
        .frame_store = &preview_store,
    };
    if (preview_frame_store_init(&preview_store) < 0) {
        LOG_ERROR("preview_frame_store_init failed\n");
        camera_controls_deinit(&camera_controls);
        camera_deinit(&camera);
        frame_queue_destroy(queue);
        return -1;
    }
    if (jpeg_preview_init(&jpeg_preview, &preview_cfg) < 0) {
        LOG_ERROR("jpeg_preview_init failed\n");
        preview_frame_store_deinit(&preview_store);
        camera_controls_deinit(&camera_controls);
        camera_deinit(&camera);
        frame_queue_destroy(queue);
        return -1;
    }
#endif

    udp_streamer_t streamer;
    int udp_enabled = 0;
    memset(&streamer, 0, sizeof(streamer));
    streamer.fd = -1;

    /* 4. 可选初始化 UDP 输出模块。 */
    /*
     * 只有用户传了 UDP 目标时才启用 UDP 输出。
     * 这里初始化失败说明目标地址、socket 或发包缓冲区不可用。
     */
    if (args.udp_host) {
        udp_streamer_config_t stream_cfg = {
            .host = args.udp_host,
            .port = args.udp_port,
            .max_datagram_size = UDP_STREAMER_DEFAULT_DATAGRAM_SIZE,
        };

        if (udp_streamer_init(&streamer, &stream_cfg) < 0) {
            LOG_ERROR("udp_streamer_init failed\n");
#ifdef ENABLE_JPEG_PREVIEW
            jpeg_preview_deinit(&jpeg_preview);
            preview_frame_store_deinit(&preview_store);
#endif
            camera_controls_deinit(&camera_controls);
            camera_deinit(&camera);
            frame_queue_destroy(queue);
            return -1;
        }

        udp_enabled = 1;
    }

#ifdef ENABLE_MPP_RTSP
    mpp_h264_rtsp_t rtsp_streamer;
    int rtsp_enabled = 0;
    memset(&rtsp_streamer, 0, sizeof(rtsp_streamer));

    /* 5. 可选初始化 MPP H.264 + RTSP 输出模块。 */
    if (args.rtsp_requested) {
        /* RTSP 使用摄像头实际确认的宽高和帧率，避免编码器参数与输入帧不一致。 */
        mpp_h264_rtsp_config_t rtsp_cfg = {
            .width = camera.width,
            .height = camera.height,
            .fps = camera.fps,
            .bitrate = args.rtsp_bitrate,
            .rtsp_port = args.rtsp_port,
            .rtsp_path = args.rtsp_path,
            .record_dir = args.record_dir,
            .recording_storage_validator = validate_pinned_recording_storage,
            .recording_storage_validator_opaque = NULL,
#ifdef ENABLE_AUDIO_RECORDING
            .audio_enabled = args.audio_requested,
            .audio_device = args.audio_device,
            .audio_sample_rate = args.audio_rate,
            .audio_channels = args.audio_channels,
            .audio_bitrate = args.audio_bitrate,
#endif
        };

        if (mpp_h264_rtsp_init(&rtsp_streamer, &rtsp_cfg) < 0) {
            LOG_ERROR("mpp_h264_rtsp_init failed\n");
            udp_streamer_deinit(&streamer);
#ifdef ENABLE_JPEG_PREVIEW
            jpeg_preview_deinit(&jpeg_preview);
            preview_frame_store_deinit(&preview_store);
#endif
            camera_controls_deinit(&camera_controls);
            camera_deinit(&camera);
            frame_queue_destroy(queue);
            return -1;
        }

        rtsp_enabled = 1;
    }
#endif

    /* 6. 创建统一 stats；主线程写入流水线数据，HTTP 线程读取一致性快照。 */
    app_stats_t app_stats;
    if (app_stats_init(&app_stats) < 0) {
        LOG_ERROR("app_stats_init failed\n");
#ifdef ENABLE_MPP_RTSP
        mpp_h264_rtsp_deinit(&rtsp_streamer);
#endif
        udp_streamer_deinit(&streamer);
#ifdef ENABLE_JPEG_PREVIEW
        jpeg_preview_deinit(&jpeg_preview);
        preview_frame_store_deinit(&preview_store);
#endif
        camera_controls_deinit(&camera_controls);
        camera_deinit(&camera);
        frame_queue_destroy(queue);
        return -1;
    }

#ifdef ENABLE_MPP_RTSP
    app_stats_set_outputs(&app_stats, rtsp_enabled, rtsp_enabled);
#else
    app_stats_set_outputs(&app_stats, 0, 0);
#endif

#ifdef ENABLE_JPEG_PREVIEW
    {
        jpeg_preview_snapshot_t preview_snapshot;
        jpeg_preview_get_stats(&jpeg_preview, &preview_snapshot);
        app_stats_update_preview(&app_stats, preview_snapshot.enabled,
                                 preview_snapshot.frames, preview_snapshot.errors,
                                 preview_snapshot.width, preview_snapshot.height,
                                 preview_snapshot.age_ms);
    }
#endif

#ifdef ENABLE_HTTP_CONTROL
    /* 7. 启动 HTTP 控制面；未启用 RTSP 时仍可查询状态，但 IDR 接口返回 503。 */
    http_control_server_t http_server;
#ifdef ENABLE_MPP_RTSP
    http_media_control_context_t http_media_context = {
        .streamer = &rtsp_streamer,
        .stats = &app_stats,
    };
    {
        const char *configured_path = getenv("RK_CAPTURE_STORAGE_CONFIG");
        recording_storage_policy_config_t policy;
        int load_result;
        if (configured_path && configured_path[0]) {
            snprintf(http_media_context.storage_policy_path,
                     sizeof(http_media_context.storage_policy_path), "%s",
                     configured_path);
        } else if (access("/userdata", W_OK) == 0) {
            snprintf(http_media_context.storage_policy_path,
                     sizeof(http_media_context.storage_policy_path),
                     "/userdata/rk_capture_storage.conf");
        } else {
            snprintf(http_media_context.storage_policy_path,
                     sizeof(http_media_context.storage_policy_path),
                     "./rk_capture_storage.conf");
        }
        load_result = recording_storage_policy_load(
            http_media_context.storage_policy_path, &policy);
        if (rtsp_enabled && load_result > 0) {
            if (mpp_h264_rtsp_set_storage_policy(
                    &rtsp_streamer, policy.full_policy,
                    policy.minimum_free_bytes) == 0) {
                LOG_INFO("recording: loaded storage policy from %s\n",
                         http_media_context.storage_policy_path);
            }
        } else if (load_result < 0) {
            LOG_WARN("recording: ignoring invalid storage policy file %s\n",
                     http_media_context.storage_policy_path);
        }
    }
    snprintf(http_media_context.recording_target_id,
             sizeof(http_media_context.recording_target_id), "%s",
             initial_record_target);
    if (rtsp_enabled) sync_recording_stats(&http_media_context);
#endif
    http_control_server_config_t http_cfg = {
        .port = args.http_port,
        .stats = &app_stats,
        .camera_controls_snapshot = camera_controls.initialized
                                        ? http_camera_controls_snapshot : NULL,
        .camera_control_update = camera_controls.initialized
                                     ? http_camera_control_update : NULL,
        .camera_control_opaque = camera_controls.initialized
                                     ? &camera_controls : NULL,
#ifdef ENABLE_MPP_RTSP
        .request_idr = rtsp_enabled ? http_request_idr : NULL,
        .start_recording = rtsp_enabled ? http_start_recording : NULL,
        .stop_recording = rtsp_enabled ? http_stop_recording : NULL,
        .set_record_directory = rtsp_enabled ? http_set_record_directory : NULL,
        .validate_record_path = rtsp_enabled ? validate_recording_storage : NULL,
        .record_path_validator_opaque = NULL,
        .storage_snapshot = rtsp_enabled ? http_storage_snapshot : NULL,
        .set_storage_policy = rtsp_enabled ? http_set_storage_policy : NULL,
        .eject_storage = rtsp_enabled ? http_eject_storage : NULL,
        .restart_stream = rtsp_enabled ? http_restart_stream : NULL,
        .control_opaque = rtsp_enabled ? &http_media_context : NULL,
        .clients_snapshot = rtsp_enabled ? http_clients_snapshot : NULL,
        .disconnect_rtsp_client = rtsp_enabled ? http_disconnect_rtsp_client : NULL,
#else
        .request_idr = NULL,
        .start_recording = NULL,
        .stop_recording = NULL,
        .set_record_directory = NULL,
        .validate_record_path = NULL,
        .record_path_validator_opaque = NULL,
        .storage_snapshot = NULL,
        .set_storage_policy = NULL,
        .eject_storage = NULL,
        .restart_stream = NULL,
        .control_opaque = NULL,
        .clients_snapshot = NULL,
        .disconnect_rtsp_client = NULL,
#endif
#ifdef ENABLE_JPEG_PREVIEW
        .preview = &jpeg_preview,
#endif
    };
    memset(&http_server, 0, sizeof(http_server));
    http_server.listen_fd = -1;
    if (http_control_server_start(&http_server, &http_cfg) < 0) {
        LOG_ERROR("http_control_server_start failed on port %d\n", args.http_port);
        app_stats_deinit(&app_stats);
#ifdef ENABLE_MPP_RTSP
        mpp_h264_rtsp_deinit(&rtsp_streamer);
#endif
        udp_streamer_deinit(&streamer);
#ifdef ENABLE_JPEG_PREVIEW
        jpeg_preview_deinit(&jpeg_preview);
        preview_frame_store_deinit(&preview_store);
#endif
        camera_controls_deinit(&camera_controls);
        camera_deinit(&camera);
        frame_queue_destroy(queue);
        return -1;
    }
#endif

    /* 8. 启动摄像头采集线程，之后 frame_queue 会开始收到 video_frame_t。 */
    /* 所有输出模块准备好之后再启动摄像头，防止启动后帧已经来了但消费者没准备好。 */
    if (camera_start(&camera) < 0) {
        LOG_ERROR("camera_start failed\n");
#ifdef ENABLE_HTTP_CONTROL
        http_control_server_stop(&http_server);
#endif
        app_stats_deinit(&app_stats);
#ifdef ENABLE_MPP_RTSP
        mpp_h264_rtsp_deinit(&rtsp_streamer);
#endif
        udp_streamer_deinit(&streamer);
#ifdef ENABLE_JPEG_PREVIEW
        jpeg_preview_deinit(&jpeg_preview);
        preview_frame_store_deinit(&preview_store);
#endif
        camera_controls_deinit(&camera_controls);
        camera_deinit(&camera);
        frame_queue_destroy(queue);
        return -1;
    }

    LOG_INFO("main: consuming frames%s%s, press Ctrl+C to stop\n",
            udp_enabled ? ", sending UDP stream" : "",
#ifdef ENABLE_MPP_RTSP
            rtsp_enabled ? ", encoding H.264 RTSP stream" : ""
#else
            ""
#endif
    );

    unsigned long frames = 0;
    unsigned long bytes = 0;
    double start = monotonic_seconds();

    /*
     * 9. 主消费循环：
     *    从 frame_queue 取出一帧，送到 UDP/RTSP，刷新 HTTP 可读的统一 stats，
     *    并定期打印统计日志。
     */
    while (g_running) {
        video_frame_t frame;
        /* 最多等 1 秒，便于 Ctrl+C 后循环及时检查 g_running。 */
        int ret = frame_queue_pop_timeout(queue, &frame, 1000);

        /* 超时不算错误，继续等下一帧。 */
        if (ret == FRAME_QUEUE_TIMEOUT) {
            continue;
        }

        /* 队列被停止且没有剩余帧时退出主循环。 */
        if (ret == FRAME_QUEUE_STOPPED) {
            break;
        }

        frames++;
        bytes += frame.size;

        /* 如果启用了 UDP，就把原始帧按 UDP 分片发出去。 */
        if (udp_enabled) {
            udp_streamer_send_frame(&streamer, &frame);
        }

#ifdef ENABLE_MPP_RTSP
        /* 如果启用了 RTSP，就把 NV12 帧送入 MPP 编码成 H.264。 */
        if (rtsp_enabled) {
            mpp_h264_rtsp_send_frame(&rtsp_streamer, &frame);
        }
#endif

#ifdef ENABLE_JPEG_PREVIEW
        jpeg_preview_submit(&jpeg_preview, &frame);
#endif

        /* 一次加锁提交关联字段，避免 /status 读到跨帧拼接的统计值。 */
        app_stats_update_pipeline(&app_stats, frames, bytes,
                                  frame_queue_size(queue),
                                  frame_queue_dropped_count(queue),
#ifdef ENABLE_MPP_RTSP
                                  rtsp_enabled ? mpp_h264_rtsp_frames_in(&rtsp_streamer) : 0,
                                  rtsp_enabled ? mpp_h264_rtsp_packets_out(&rtsp_streamer) : 0,
                                  rtsp_enabled ? mpp_h264_rtsp_encode_errors(&rtsp_streamer) : 0,
                                  rtsp_enabled ? mpp_h264_rtsp_rtp_packets_sent(&rtsp_streamer) : 0
#else
                                  0, 0, 0, 0
#endif
        );

#if defined(ENABLE_HTTP_CONTROL) && defined(ENABLE_MPP_RTSP)
        if (rtsp_enabled) sync_recording_stats(&http_media_context);
#endif

        /* 每 100 帧打印一次紧凑统计。 */
        if (frames % 100 == 0) {
            double t = monotonic_seconds();
            double total_elapsed = t - start;
            char line[512];
            int pos = 0;

            pos += snprintf(line + pos, sizeof(line) - pos,
                           "frames=%lu fps=%.1f q=%d drop=%lu",
                           frames,
                           total_elapsed > 0.0 ? (double)frames / total_elapsed : 0.0,
                           frame_queue_size(queue),
                           frame_queue_dropped_count(queue));

#ifdef ENABLE_MPP_RTSP
            if (rtsp_enabled) {
                pos += snprintf(line + pos, sizeof(line) - pos,
                               " enc_in=%lu enc_out=%lu enc_err=%lu rtp=%lu",
                               mpp_h264_rtsp_frames_in(&rtsp_streamer),
                               mpp_h264_rtsp_packets_out(&rtsp_streamer),
                               mpp_h264_rtsp_encode_errors(&rtsp_streamer),
                               mpp_h264_rtsp_rtp_packets_sent(&rtsp_streamer));
#ifdef ENABLE_AUDIO_RECORDING
                if (args.audio_requested) {
                    pos += snprintf(line + pos, sizeof(line) - pos,
                                   " artp=%lu artp_drop=%lu",
                                   mpp_h264_rtsp_audio_rtp_packets_sent(&rtsp_streamer),
                                   mpp_h264_rtsp_audio_rtp_dropped(&rtsp_streamer));
                }
#endif
            }
#endif

            if (udp_enabled) {
                pos += snprintf(line + pos, sizeof(line) - pos,
                               " udp_fr=%lu udp_pkt=%lu udp_err=%lu",
                               udp_streamer_frames_sent(&streamer),
                               udp_streamer_packets_sent(&streamer),
                               udp_streamer_send_errors(&streamer));
            }

#ifdef ENABLE_JPEG_PREVIEW
            {
                jpeg_preview_snapshot_t preview_snapshot;
                jpeg_preview_get_stats(&jpeg_preview, &preview_snapshot);
                app_stats_update_preview(&app_stats, preview_snapshot.enabled,
                                         preview_snapshot.frames, preview_snapshot.errors,
                                         preview_snapshot.width, preview_snapshot.height,
                                         preview_snapshot.age_ms);
            }
#endif

            if (pos > 0 && (size_t)pos < sizeof(line)) {
                LOG_INFO("%s\n", line);
            }
        }

        /* UDP/MPP 和 stats 都已消费完当前帧，释放主线程持有的数据。 */
        video_frame_free(&frame);
    }

    LOG_INFO("stopping...\n");

#ifdef ENABLE_HTTP_CONTROL
    /* 先停止 HTTP，确保后续销毁 stats 和编码器时不再有控制线程访问它们。 */
    http_control_server_stop(&http_server);
#endif

    /* 10. 停止采集并唤醒队列消费者，进入统一清理阶段。 */
    camera_stop(&camera);
    frame_queue_stop(queue);

    /* 清理队列里还没消费的帧 */
    while (1) {
        video_frame_t frame;
        int ret = frame_queue_pop_timeout(queue, &frame, 0);
        if (ret != FRAME_QUEUE_OK) {
            break;
        }
        video_frame_free(&frame);
    }

#ifdef ENABLE_JPEG_PREVIEW
    jpeg_preview_deinit(&jpeg_preview);
    preview_frame_store_deinit(&preview_store);
#endif

    camera_controls_deinit(&camera_controls);
    camera_deinit(&camera);
#ifdef ENABLE_MPP_RTSP
    mpp_h264_rtsp_deinit(&rtsp_streamer);
#endif
    udp_streamer_deinit(&streamer);
    frame_queue_destroy(queue);
    app_stats_deinit(&app_stats);

    LOG_INFO("exit, total frames=%lu, total bytes=%lu\n", frames, bytes);
    return 0;
}
