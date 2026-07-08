#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "camera_capture.h"
#include "frame_queue.h"
#include "udp_streamer.h"

/*
 * g_running
 * 主循环运行标志。信号处理函数只修改 sig_atomic_t，避免在信号上下文里做复杂工作。
 */
static volatile sig_atomic_t g_running = 1;

/*
 * on_signal
 * 捕获 SIGINT/SIGTERM，把主循环退出标志置 0。
 */
static void on_signal(int signo)
{
    (void)signo;
    g_running = 0;
}

/*
 * fourcc_to_string
 * 将 V4L2 FourCC 像素格式转换成日志中可读的 4 字符串。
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
 */
static double now_sec(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1000000000.0;
}

/*
 * usage
 * 打印命令行参数说明。
 */
static void usage(const char *prog)
{
    fprintf(stderr, "Usage: %s [device] [width] [height] [fps] [udp_ip] [udp_port]\n", prog);
    fprintf(stderr, "Example:\n");
    fprintf(stderr, "  %s /dev/video0 1280 720 30\n", prog);
    fprintf(stderr, "  %s /dev/video0 1280 720 30 192.168.1.10 5000\n", prog);
    fprintf(stderr, "\n");
    fprintf(stderr, "UDP output sends raw captured frames with a small fragment header.\n");
}

/*
 * main
 * Demo 入口：解析参数、创建帧队列、启动摄像头采集线程，并持续消费帧做统计。
 *
 * 真实项目可以把主循环中 video_frame_free 前的位置替换为编码、推流或算法处理。
 */
int main(int argc, char *argv[])
{
    const char *dev_name = "/dev/video0";
    int width = 1280;
    int height = 720;
    int fps = 30;
    const char *udp_host = NULL;
    int udp_port = 0;

    if (argc == 2 && strcmp(argv[1], "-h") == 0) {
        usage(argv[0]);
        return 0;
    }

    if (argc >= 2) {
        dev_name = argv[1];
    }
    if (argc >= 4) {
        width = atoi(argv[2]);
        height = atoi(argv[3]);
    }
    if (argc >= 5) {
        fps = atoi(argv[4]);
    }
    if (argc >= 7) {
        udp_host = argv[5];
        udp_port = atoi(argv[6]);
    } else if (argc == 6) {
        usage(argv[0]);
        return -1;
    }

    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);

    frame_queue_t *queue = NULL;
    if (frame_queue_create(&queue, 8) < 0) {
        fprintf(stderr, "frame_queue_create failed\n");
        return -1;
    }

    camera_context_t camera;
    camera_config_t cfg = {
        .dev_name = dev_name,
        .width = width,
        .height = height,
        .fps = fps,
        .buffer_count = CAMERA_DEFAULT_BUFFER_COUNT,
        .frame_queue = queue,
    };

    if (camera_init(&camera, &cfg) < 0) {
        fprintf(stderr, "camera_init failed\n");
        frame_queue_destroy(queue);
        return -1;
    }

    udp_streamer_t streamer;
    int udp_enabled = 0;
    memset(&streamer, 0, sizeof(streamer));
    streamer.fd = -1;

    if (udp_host) {
        udp_streamer_config_t stream_cfg = {
            .host = udp_host,
            .port = udp_port,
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

    if (camera_start(&camera) < 0) {
        fprintf(stderr, "camera_start failed\n");
        udp_streamer_deinit(&streamer);
        camera_deinit(&camera);
        frame_queue_destroy(queue);
        return -1;
    }

    fprintf(stderr, "main: consuming frames%s, press Ctrl+C to stop\n",
            udp_enabled ? " and sending UDP stream" : "");

    unsigned long frames = 0;
    unsigned long bytes = 0;
    double start = now_sec();
    double last = start;

    while (g_running) {
        video_frame_t frame;
        int ret = frame_queue_pop_timeout(queue, &frame, 1000);

        if (ret == FRAME_QUEUE_TIMEOUT) {
            continue;
        }

        if (ret == FRAME_QUEUE_STOPPED) {
            break;
        }

        frames++;
        bytes += frame.size;

        if (udp_enabled) {
            udp_streamer_send_frame(&streamer, &frame);
        }

        if (frames % 100 == 0) {
            double t = now_sec();
            double total_elapsed = t - start;
            double interval_elapsed = t - last;
            char fourcc[5];
            fourcc_to_string(frame.pixelformat, fourcc);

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
    udp_streamer_deinit(&streamer);
    frame_queue_destroy(queue);

    fprintf(stderr, "exit, total frames=%lu, total bytes=%lu\n", frames, bytes);
    return 0;
}
