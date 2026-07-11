/*
 * main.c
 * 项目总入口，负责把各个模块串成一条采集/推流链路。
 *
 * 整体思路：
 * 1. 解析命令行参数，得到摄像头、UDP、RTSP 配置。
 * 2. 创建 frame_queue，作为采集线程和主线程之间的缓冲。
 * 3. 初始化 V4L2 摄像头模块，采集线程后续会不断往队列里放帧。
 * 4. 按参数可选初始化 UDP 原始帧输出或 MPP H.264 + RTSP 输出。
 * 5. 主线程循环从队列取帧，统计信息，并把帧送到启用的输出模块。
 * 6. 收到 Ctrl+C 或停止信号后，按相反顺序释放资源。
 */

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "camera_capture.h"
#include "frame_queue.h"
#include "udp_streamer.h"

#ifdef ENABLE_MPP_RTSP
#include "mpp_h264_rtsp.h"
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

/*
 * fourcc_to_string
 * 将 V4L2 FourCC 像素格式转换成日志中可读的 4 字符串。
 *
 * 例如 V4L2_PIX_FMT_NV12 会在日志中显示为 "NV12"。
 *
 * 参数:
 *   fmt V4L2 FourCC 像素格式整数。
 *   out 输出缓冲区，长度至少为 5，用于保存 4 字符字符串和结尾 '\0'。
 *
 * 返回值:
 *   无。
 */
static void fourcc_to_string(uint32_t fmt, char out[5])
{
    out[0] = (char)(fmt & 0xff);
    out[1] = (char)((fmt >> 8) & 0xff);
    out[2] = (char)((fmt >> 16) & 0xff);
    out[3] = (char)((fmt >> 24) & 0xff);
    out[4] = '\0';
}

/*
 * now_sec
 * 读取单调时钟并转换成秒，用于统计运行时长和平均帧率。
 *
 * 参数:
 *   无。
 *
 * 返回值:
 *   当前 CLOCK_MONOTONIC 时间，单位秒。
 */
static double now_sec(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1000000000.0;
}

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

    /* UDP 原始帧推流参数；udp_host 为 NULL 表示不启用。 */
    const char *udp_host;
    int udp_port;

    /* RTSP H.264 推流参数；rtsp_requested 为 1 表示用户请求启用。 */
    int rtsp_requested;
    int rtsp_port;
    int rtsp_bitrate;
    const char *rtsp_path;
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
}

/*
 * parse_named_options
 * 解析 --udp/--rtsp 等命名选项。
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
    int option_start = 5;

    app_config_set_defaults(cfg);

    if (argc == 2 && strcmp(argv[1], "-h") == 0) {
        return 1;
    }

    if (argc >= 2) {
        cfg->dev_name = argv[1];
    }
    if (argc >= 4) {
        cfg->width = atoi(argv[2]);
        cfg->height = atoi(argv[3]);
    }
    if (argc >= 5) {
        cfg->fps = atoi(argv[4]);
    }

    /*
     * 兼容旧用法：
     * ./rk_capture_demo /dev/video0 1280 720 30 192.168.1.10 5000
     */
    if (argc >= 7 && argv[5][0] != '-') {
        cfg->udp_host = argv[5];
        cfg->udp_port = atoi(argv[6]);
        option_start = 7;
    } else if (argc == 6 && argv[5][0] != '-') {
        return -1;
    }

    return parse_named_options(cfg, argc, argv, option_start);
}

/* =========================
 * 程序主流程
 * ========================= */

/*
 * main
 * Demo 入口，按“解析参数 -> 初始化模块 -> 启动采集 -> 消费帧 -> 清理资源”的顺序执行。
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

    /*
     * RTSP 依赖 Rockchip MPP。若编译时没有 ENABLE_MPP_RTSP，
     * 这里提前拒绝运行期的 --rtsp 请求，避免后面出现未定义资源。
     */
#ifndef ENABLE_MPP_RTSP
    if (args.rtsp_requested) {
        fprintf(stderr,
                "error: RTSP output is not built. Rebuild with: make ENABLE_MPP_RTSP=1\n");
        return -1;
    }
    (void)args.rtsp_port;
    (void)args.rtsp_bitrate;
    (void)args.rtsp_path;
#endif

    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);

    /* 2. 创建帧队列：camera_capture 生产帧，main 消费帧。 */
    /* 帧队列连接采集线程和主线程，容量 8 表示最多缓存 8 帧。 */
    frame_queue_t *queue = NULL;
    if (frame_queue_create(&queue, 8) < 0) {
        fprintf(stderr, "frame_queue_create failed\n");
        return -1;
    }

    camera_context_t camera;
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
        fprintf(stderr, "camera_init failed\n");
        frame_queue_destroy(queue);
        return -1;
    }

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
            fprintf(stderr, "udp_streamer_init failed\n");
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
        };

        if (mpp_h264_rtsp_init(&rtsp_streamer, &rtsp_cfg) < 0) {
            fprintf(stderr, "mpp_h264_rtsp_init failed\n");
            udp_streamer_deinit(&streamer);
            camera_deinit(&camera);
            frame_queue_destroy(queue);
            return -1;
        }

        rtsp_enabled = 1;
    }
#endif

    /* 6. 启动摄像头采集线程，之后 frame_queue 会开始收到 video_frame_t。 */
    /* 所有输出模块准备好之后再启动摄像头，防止启动后帧已经来了但消费者没准备好。 */
    if (camera_start(&camera) < 0) {
        fprintf(stderr, "camera_start failed\n");
#ifdef ENABLE_MPP_RTSP
        mpp_h264_rtsp_deinit(&rtsp_streamer);
#endif
        udp_streamer_deinit(&streamer);
        camera_deinit(&camera);
        frame_queue_destroy(queue);
        return -1;
    }

    fprintf(stderr, "main: consuming frames%s%s, press Ctrl+C to stop\n",
            udp_enabled ? ", sending UDP stream" : "",
#ifdef ENABLE_MPP_RTSP
            rtsp_enabled ? ", encoding H.264 RTSP stream" : ""
#else
            ""
#endif
    );

    unsigned long frames = 0;
    unsigned long bytes = 0;
    double start = now_sec();
    double last = start;

    /*
     * 7. 主消费循环：
     *    从 frame_queue 取出一帧，根据运行参数送到 UDP/RTSP，并定期打印统计。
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

        /* 每 100 帧打印一次统计，避免每帧刷日志影响性能。 */
        if (frames % 100 == 0) {
            double t = now_sec();
            double total_elapsed = t - start;
            double interval_elapsed = t - last;
            char fourcc[5];
            fourcc_to_string(frame.pixelformat, fourcc);

            /* UDP 模式下额外打印 UDP 帧数、包数和错误数。 */
            if (udp_enabled) {
                fprintf(stderr,
                        "frames=%lu, avg_fps=%.2f, queue=%d, dropped=%lu, udp_frames=%lu, udp_packets=%lu, udp_errors=%lu, last_frame=%dx%d %s %zu bytes\n",
                        frames,
                        total_elapsed > 0.0 ? (double)frames / total_elapsed : 0.0,
                        frame_queue_size(queue),
                        frame_queue_dropped_count(queue),
                        udp_streamer_frames_sent(&streamer),
                        udp_streamer_packets_sent(&streamer),
                        udp_streamer_send_errors(&streamer),
                        frame.width,
                        frame.height,
                        fourcc,
                        frame.size);
            } else {
                fprintf(stderr,
                        "frames=%lu, avg_fps=%.2f, queue=%d, dropped=%lu, last_frame=%dx%d %s %zu bytes\n",
                        frames,
                        total_elapsed > 0.0 ? (double)frames / total_elapsed : 0.0,
                        frame_queue_size(queue),
                        frame_queue_dropped_count(queue),
                        frame.width,
                        frame.height,
                        fourcc,
                        frame.size);
            }

#ifdef ENABLE_MPP_RTSP
            /* RTSP 模式下额外打印编码和 RTP 发送统计，便于确认播放器拉流状态。 */
            if (rtsp_enabled) {
                fprintf(stderr,
                        "rtsp_frames_in=%lu, h264_packets=%lu, rtp_packets=%lu, rtsp_errors=%lu, url=rtsp://<board-ip>:%d/%s\n",
                        mpp_h264_rtsp_frames_in(&rtsp_streamer),
                        mpp_h264_rtsp_packets_out(&rtsp_streamer),
                        mpp_h264_rtsp_rtp_packets_sent(&rtsp_streamer),
                        mpp_h264_rtsp_encode_errors(&rtsp_streamer),
                        args.rtsp_port,
                        args.rtsp_path);
            }
#endif

            (void)interval_elapsed;
            last = t;
        }

        /*
         * 这里就是后续接编码器的位置。
         * 现在 demo 只统计帧数，然后释放这一帧。
         */
        video_frame_free(&frame);
    }

    fprintf(stderr, "stopping...\n");

    /* 8. 停止采集并唤醒队列消费者，进入统一清理阶段。 */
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

    camera_deinit(&camera);
#ifdef ENABLE_MPP_RTSP
    mpp_h264_rtsp_deinit(&rtsp_streamer);
#endif
    udp_streamer_deinit(&streamer);
    frame_queue_destroy(queue);

    fprintf(stderr, "exit, total frames=%lu, total bytes=%lu\n", frames, bytes);
    return 0;
}
