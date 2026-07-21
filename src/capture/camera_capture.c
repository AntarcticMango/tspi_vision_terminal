#include "capture/camera_capture.h"
#include "common/utils.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/select.h>
#include <time.h>
#include <unistd.h>

#include "common/logger.h"

/*
 * xioctl
 * 对 ioctl 做一层 EINTR 重试封装，避免系统调用被信号打断时直接失败。
 *
 * 参数:
 *   fd      已打开的设备文件描述符。
 *   request ioctl 请求码，例如 VIDIOC_QUERYCAP。
 *   arg     传给 ioctl 的参数结构指针。
 *
 * 返回值:
 *   ioctl 的返回值；成功通常为 0，失败为 -1 并设置 errno。
 */
static int xioctl(int fd, unsigned long request, void *arg)
{
    int ret;

    do {
        ret = ioctl(fd, request, arg);
    } while (ret < 0 && errno == EINTR);

    return ret;
}

/*
 * camera_check_capability
 * 查询设备能力，确认当前设备支持多平面视频采集和 streaming I/O。
 *
 * 参数:
 *   fd 已打开的 V4L2 摄像头设备文件描述符。
 *
 * 返回值:
 *   0  表示设备能力满足项目要求。
 *  -1  表示查询失败或设备不支持所需能力。
 */
static int camera_check_capability(int fd)
{
    struct v4l2_capability cap;
    memset(&cap, 0, sizeof(cap));

    if (xioctl(fd, VIDIOC_QUERYCAP, &cap) < 0) {
        perror("VIDIOC_QUERYCAP");
        return -1;
    }

    LOG_INFO("Driver : %s\n", cap.driver);
    LOG_INFO("Card   : %s\n", cap.card);
    LOG_INFO("Bus    : %s\n", cap.bus_info);

    uint32_t caps = cap.capabilities;
    if (cap.capabilities & V4L2_CAP_DEVICE_CAPS) {
        caps = cap.device_caps;
    }

    if (!(caps & V4L2_CAP_VIDEO_CAPTURE_MPLANE)) {
        LOG_ERROR("error: device does not support V4L2_CAP_VIDEO_CAPTURE_MPLANE\n");
        return -1;
    }

    if (!(caps & V4L2_CAP_STREAMING)) {
        LOG_ERROR("error: device does not support V4L2_CAP_STREAMING\n");
        return -1;
    }

    return 0;
}

/*
 * camera_set_format
 * 请求摄像头输出指定宽高、NV12 格式和帧率，并读取驱动最终确认的实际格式。
 *
 * V4L2 驱动可能调整宽高、plane 数量或 bytesperline，因此后续流程必须以
 * VIDIOC_G_FMT 返回的实际值为准。
 *
 * 参数:
 *   ctx    摄像头上下文，必须已经打开有效 fd。
 *   width  请求的采集宽度。
 *   height 请求的采集高度。
 *   fps    请求的采集帧率。
 *
 * 返回值:
 *   0  表示格式设置并读取成功。
 *  -1  表示格式设置失败、读取失败或驱动返回非法 plane 数。
 */
static int camera_set_format(camera_context_t *ctx, int width, int height, int fps)
{
    struct v4l2_format fmt;
    memset(&fmt, 0, sizeof(fmt));

    fmt.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    fmt.fmt.pix_mp.width = (uint32_t)width;
    fmt.fmt.pix_mp.height = (uint32_t)height;
    fmt.fmt.pix_mp.pixelformat = V4L2_PIX_FMT_NV12;
    fmt.fmt.pix_mp.field = V4L2_FIELD_NONE;

    if (xioctl(ctx->fd, VIDIOC_S_FMT, &fmt) < 0) {
        perror("VIDIOC_S_FMT");
        return -1;
    }

    struct v4l2_streamparm parm;
    memset(&parm, 0, sizeof(parm));

    parm.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    parm.parm.capture.timeperframe.numerator = 1;
    parm.parm.capture.timeperframe.denominator = (uint32_t)fps;

    if (xioctl(ctx->fd, VIDIOC_S_PARM, &parm) < 0) {
        perror("warning: VIDIOC_S_PARM");
    }

    memset(&fmt, 0, sizeof(fmt));
    fmt.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;

    if (xioctl(ctx->fd, VIDIOC_G_FMT, &fmt) < 0) {
        perror("VIDIOC_G_FMT");
        return -1;
    }

    ctx->width = (int)fmt.fmt.pix_mp.width;
    ctx->height = (int)fmt.fmt.pix_mp.height;
    ctx->fps = fps;
    ctx->pixelformat = fmt.fmt.pix_mp.pixelformat;
    ctx->num_planes = fmt.fmt.pix_mp.num_planes;
    for (unsigned int i = 0; i < ctx->num_planes && i < VIDEO_MAX_PLANES; i++) {
        ctx->plane_strides[i] = fmt.fmt.pix_mp.plane_fmt[i].bytesperline;
    }

    char fourcc[5];
    fourcc_to_string(ctx->pixelformat, fourcc);

    LOG_INFO("Actual format:\n");
    LOG_INFO("  width      : %d\n", ctx->width);
    LOG_INFO("  height     : %d\n", ctx->height);
    LOG_INFO("  pixformat  : %s\n", fourcc);
    LOG_INFO("  num_planes : %u\n", ctx->num_planes);

    for (unsigned int i = 0; i < ctx->num_planes; i++) {
        LOG_INFO("  plane[%u] bytesperline: %u\n",
                i, fmt.fmt.pix_mp.plane_fmt[i].bytesperline);
        LOG_INFO("  plane[%u] sizeimage   : %u\n",
                i, fmt.fmt.pix_mp.plane_fmt[i].sizeimage);
    }

    if (ctx->num_planes == 0 || ctx->num_planes > VIDEO_MAX_PLANES) {
        LOG_ERROR("error: invalid num_planes: %u\n", ctx->num_planes);
        return -1;
    }

    if (ctx->pixelformat != V4L2_PIX_FMT_NV12) {
        LOG_WARN("warning: actual pixelformat is not NV12\n");
    }

    return 0;
}

/*
 * camera_request_and_map_buffers
 * 向驱动申请 mmap 类型采集 buffer，查询每个 buffer/plane 的 offset，
 * 映射到用户态后立即 QBUF 入队，供 STREAMON 后驱动填充图像数据。
 *
 * 参数:
 *   ctx          摄像头上下文，必须已经设置好格式和 plane 数量。
 *   buffer_count 期望申请的 V4L2 mmap buffer 数量。
 *
 * 返回值:
 *   0  表示申请、映射和初始 QBUF 成功。
 *  -1  表示申请 buffer、查询 buffer、mmap 或 QBUF 失败。
 */
static int camera_request_and_map_buffers(camera_context_t *ctx, int buffer_count)
{
    struct v4l2_requestbuffers req;
    memset(&req, 0, sizeof(req));

    req.count = (uint32_t)buffer_count;
    req.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    req.memory = V4L2_MEMORY_MMAP;

    if (xioctl(ctx->fd, VIDIOC_REQBUFS, &req) < 0) {
        perror("VIDIOC_REQBUFS");
        return -1;
    }

    if (req.count < 2) {
        LOG_ERROR("error: not enough buffers, count=%u\n", req.count);
        return -1;
    }

    ctx->buffer_count = req.count;
    ctx->buffers = calloc(ctx->buffer_count, sizeof(camera_mmap_buffer_t));
    if (!ctx->buffers) {
        perror("calloc buffers");
        return -1;
    }

    LOG_INFO("Buffer count: %u\n", ctx->buffer_count);

    for (unsigned int i = 0; i < ctx->buffer_count; i++) {
        struct v4l2_buffer buf;
        struct v4l2_plane planes[VIDEO_MAX_PLANES];

        memset(&buf, 0, sizeof(buf));
        memset(planes, 0, sizeof(planes));

        buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
        buf.memory = V4L2_MEMORY_MMAP;
        buf.index = i;
        buf.length = ctx->num_planes;
        buf.m.planes = planes;

        if (xioctl(ctx->fd, VIDIOC_QUERYBUF, &buf) < 0) {
            perror("VIDIOC_QUERYBUF");
            return -1;
        }

        for (unsigned int p = 0; p < ctx->num_planes; p++) {
            ctx->buffers[i].length[p] = planes[p].length;
            ctx->buffers[i].start[p] = mmap(NULL,
                                            planes[p].length,
                                            PROT_READ | PROT_WRITE,
                                            MAP_SHARED,
                                            ctx->fd,
                                            planes[p].m.mem_offset);

            if (ctx->buffers[i].start[p] == MAP_FAILED) {
                perror("mmap");
                ctx->buffers[i].start[p] = NULL;
                return -1;
            }

            LOG_INFO("Buffer[%u] Plane[%u]: length=%zu offset=%u\n",
                    i, p, ctx->buffers[i].length[p], planes[p].m.mem_offset);
        }

        if (xioctl(ctx->fd, VIDIOC_QBUF, &buf) < 0) {
            perror("VIDIOC_QBUF init");
            return -1;
        }
    }

    return 0;
}

/*
 * camera_wait_frame
 * 使用 select 等待摄像头 fd 可读。
 *
 * 返回 1 表示有帧可取，0 表示超时或被信号短暂打断，-1 表示不可恢复错误。
 *
 * 参数:
 *   ctx 摄像头上下文，必须包含有效 fd。
 *
 * 返回值:
 *   1  表示摄像头 fd 可读，可以尝试 DQBUF。
 *   0  表示等待超时或被 EINTR 打断。
 *  -1  表示 select 失败。
 */
static int camera_wait_frame(camera_context_t *ctx)
{
    fd_set fds;
    struct timeval tv;

    FD_ZERO(&fds);
    FD_SET(ctx->fd, &fds);

    tv.tv_sec = 0;
    tv.tv_usec = 200000;

    int ret = select(ctx->fd + 1, &fds, NULL, NULL, &tv);
    if (ret < 0) {
        if (errno == EINTR) {
            return 0;
        }
        perror("select");
        return -1;
    }

    if (ret == 0) {
        return 0;
    }

    return 1;
}

/*
 * copy_v4l2_frame
 * 将刚 DQBUF 得到的 V4L2 mmap buffer 复制到独立 malloc 内存中。
 *
 * 这样采集线程可以尽快 QBUF 归还驱动，而后续编码/推流仍能安全使用
 * out_frame->data，不会被驱动复用 buffer 时覆盖。
 *
 * 参数:
 *   ctx       摄像头上下文，提供 mmap buffer 地址、长度和实际视频格式。
 *   buf       刚通过 VIDIOC_DQBUF 取出的 V4L2 buffer。
 *   planes    buf 对应的多平面信息，提供每个 plane 的 bytesused。
 *   out_frame 输出参数，成功时保存复制后的帧数据和元信息。
 *
 * 返回值:
 *   0  表示复制成功，out_frame->data 由调用者负责后续释放或转移所有权。
 *  -1  表示内存分配失败。
 */
static int copy_v4l2_frame(camera_context_t *ctx,
                           const struct v4l2_buffer *buf,
                           const struct v4l2_plane *planes,
                           video_frame_t *out_frame)
{
    size_t total_size = 0;

    for (unsigned int p = 0; p < ctx->num_planes; p++) {
        size_t bytesused = planes[p].bytesused;
        size_t data_offset = planes[p].data_offset;
        if (bytesused == 0) {
            bytesused = ctx->buffers[buf->index].length[p];
            data_offset = 0;
        }
        if (data_offset > bytesused) return -1;
        total_size += bytesused - data_offset;
    }

    uint8_t *data = malloc(total_size);
    if (!data) {
        perror("malloc frame");
        return -1;
    }

    size_t offset = 0;
    size_t plane_offsets[VIDEO_MAX_PLANES] = {0};
    for (unsigned int p = 0; p < ctx->num_planes; p++) {
        size_t bytesused = planes[p].bytesused;
        size_t data_offset = planes[p].data_offset;
        if (bytesused == 0) {
            bytesused = ctx->buffers[buf->index].length[p];
            data_offset = 0;
        }

        plane_offsets[p] = offset;
        memcpy(data + offset,
               (const uint8_t *)ctx->buffers[buf->index].start[p] + data_offset,
               bytesused - data_offset);
        offset += bytesused - data_offset;
    }

    memset(out_frame, 0, sizeof(*out_frame));
    out_frame->data = data;
    out_frame->size = total_size;
    out_frame->width = ctx->width;
    out_frame->height = ctx->height;
    out_frame->pixelformat = ctx->pixelformat;
    out_frame->num_planes = ctx->num_planes;
    for (unsigned int p = 0; p < ctx->num_planes; p++) {
        out_frame->plane_offsets[p] = plane_offsets[p];
        out_frame->plane_strides[p] = ctx->plane_strides[p];
    }
    out_frame->sequence = buf->sequence;
    out_frame->timestamp = buf->timestamp;
    if ((buf->flags & V4L2_BUF_FLAG_TIMESTAMP_MASK) ==
        V4L2_BUF_FLAG_TIMESTAMP_MONOTONIC) {
        out_frame->monotonic_timestamp_us =
            (int64_t)buf->timestamp.tv_sec * 1000000LL +
            (int64_t)buf->timestamp.tv_usec;
    } else {
        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        out_frame->monotonic_timestamp_us =
            (int64_t)now.tv_sec * 1000000LL + now.tv_nsec / 1000;
    }

    return 0;
}

/*
 * camera_capture_thread
 * 摄像头后台采集线程：等待可读、DQBUF 取帧、复制数据、QBUF 归还驱动，
 * 最后把复制出来的 video_frame_t 推入 frame_queue。
 *
 * 参数:
 *   arg pthread 入口参数，实际类型是 camera_context_t *。
 *
 * 返回值:
 *   始终返回 NULL。
 */
static void *camera_capture_thread(void *arg)
{
    camera_context_t *ctx = (camera_context_t *)arg;

    LOG_INFO("capture_thread started\n");

    while (ctx->running) {
        int wait_ret = camera_wait_frame(ctx);
        if (wait_ret < 0) {
            break;
        }
        if (wait_ret == 0) {
            continue;
        }

        struct v4l2_buffer buf;
        struct v4l2_plane planes[VIDEO_MAX_PLANES];

        memset(&buf, 0, sizeof(buf));
        memset(planes, 0, sizeof(planes));

        buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
        buf.memory = V4L2_MEMORY_MMAP;
        buf.length = ctx->num_planes;
        buf.m.planes = planes;

        if (xioctl(ctx->fd, VIDIOC_DQBUF, &buf) < 0) {
            if (errno == EAGAIN) {
                continue;
            }
            perror("VIDIOC_DQBUF");
            break;
        }

        video_frame_t frame;
        int copy_ret = copy_v4l2_frame(ctx, &buf, planes, &frame);

        /*
         * 关键点：拷贝完成后，立即 QBUF 归还给驱动。
         * 后续编码 / 推流使用的是复制出来的 frame.data，避免 V4L2 buffer 被复用导致数据覆盖。
         */
        if (xioctl(ctx->fd, VIDIOC_QBUF, &buf) < 0) {
            perror("VIDIOC_QBUF after capture");
            if (copy_ret == 0) {
                video_frame_free(&frame);
            }
            break;
        }

        if (copy_ret < 0) {
            continue;
        }

        if (frame_queue_push(ctx->frame_queue, &frame) != FRAME_QUEUE_OK) {
            video_frame_free(&frame);
            break;
        }
    }

    LOG_INFO("capture_thread stopped\n");
    return NULL;
}

/*
 * camera_init
 * 初始化摄像头上下文：打开设备、检查能力、设置格式、申请并 mmap buffer。
 *
 * 成功后资源保存在 ctx 中；失败时会自动调用 camera_deinit 清理已分配资源。
 *
 * 参数:
 *   ctx 调用者提供的摄像头上下文，函数会初始化其中字段。
 *   cfg 摄像头配置，包含设备名、宽高、帧率、buffer 数和输出队列。
 *
 * 返回值:
 *   0  表示初始化成功。
 *  -1  表示参数非法、打开设备失败或任一 V4L2 初始化步骤失败。
 */
int camera_init(camera_context_t *ctx, const camera_config_t *cfg)
{
    if (!ctx || !cfg || !cfg->dev_name || !cfg->frame_queue) {
        return -1;
    }

    memset(ctx, 0, sizeof(*ctx));
    ctx->fd = -1;
    ctx->frame_queue = cfg->frame_queue;

    int width = cfg->width > 0 ? cfg->width : 1280;
    int height = cfg->height > 0 ? cfg->height : 720;
    int fps = cfg->fps > 0 ? cfg->fps : 30;
    int buffer_count = cfg->buffer_count > 0 ? cfg->buffer_count : CAMERA_DEFAULT_BUFFER_COUNT;

    ctx->fd = open(cfg->dev_name, O_RDWR | O_NONBLOCK);
    if (ctx->fd < 0) {
        perror("open camera");
        return -1;
    }

    LOG_INFO("Open camera: %s\n", cfg->dev_name);

    if (camera_check_capability(ctx->fd) < 0) {
        camera_deinit(ctx);
        return -1;
    }

    if (camera_set_format(ctx, width, height, fps) < 0) {
        camera_deinit(ctx);
        return -1;
    }

    if (camera_request_and_map_buffers(ctx, buffer_count) < 0) {
        camera_deinit(ctx);
        return -1;
    }

    return 0;
}

/*
 * camera_start
 * 对 V4L2 设备执行 STREAMON，并创建采集线程开始持续推帧。
 *
 * 参数:
 *   ctx 已经通过 camera_init 初始化的摄像头上下文。
 *
 * 返回值:
 *   0  表示 STREAMON 和线程创建成功。
 *  -1  表示参数非法、已经在 streaming 状态、STREAMON 失败或线程创建失败。
 */
int camera_start(camera_context_t *ctx)
{
    if (!ctx || ctx->fd < 0 || ctx->streaming) {
        return -1;
    }

    enum v4l2_buf_type type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;

    if (xioctl(ctx->fd, VIDIOC_STREAMON, &type) < 0) {
        perror("VIDIOC_STREAMON");
        return -1;
    }

    ctx->streaming = 1;
    ctx->running = 1;

    if (pthread_create(&ctx->thread, NULL, camera_capture_thread, ctx) != 0) {
        perror("pthread_create capture_thread");
        ctx->running = 0;
        xioctl(ctx->fd, VIDIOC_STREAMOFF, &type);
        ctx->streaming = 0;
        return -1;
    }

    ctx->thread_started = 1;
    return 0;
}

/*
 * camera_stop
 * 通知采集线程退出，等待线程结束，并对设备执行 STREAMOFF。
 *
 * 参数:
 *   ctx 摄像头上下文。
 *
 * 返回值:
 *   0  表示停止流程执行完成。
 *  -1  表示 ctx 为空。
 */
int camera_stop(camera_context_t *ctx)
{
    if (!ctx) {
        return -1;
    }

    ctx->running = 0;

    if (ctx->thread_started) {
        pthread_join(ctx->thread, NULL);
        ctx->thread_started = 0;
    }

    if (ctx->streaming && ctx->fd >= 0) {
        enum v4l2_buf_type type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
        if (xioctl(ctx->fd, VIDIOC_STREAMOFF, &type) < 0) {
            perror("VIDIOC_STREAMOFF");
        }
        ctx->streaming = 0;
    }

    return 0;
}

/*
 * camera_deinit
 * 停止仍在运行的采集流程，解除所有 mmap 映射，释放驱动 buffer 并关闭 fd。
 *
 * 参数:
 *   ctx 要释放的摄像头上下文。传入 NULL 时函数直接返回。
 *
 * 返回值:
 *   无。
 */
void camera_deinit(camera_context_t *ctx)
{
    if (!ctx) {
        return;
    }

    if (ctx->streaming || ctx->thread_started) {
        camera_stop(ctx);
    }

    if (ctx->buffers) {
        for (unsigned int i = 0; i < ctx->buffer_count; i++) {
            for (unsigned int p = 0; p < ctx->num_planes; p++) {
                if (ctx->buffers[i].start[p]) {
                    munmap(ctx->buffers[i].start[p], ctx->buffers[i].length[p]);
                    ctx->buffers[i].start[p] = NULL;
                }
            }
        }
        free(ctx->buffers);
        ctx->buffers = NULL;
    }

    if (ctx->fd >= 0) {
        struct v4l2_requestbuffers req;
        memset(&req, 0, sizeof(req));
        req.count = 0;
        req.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
        req.memory = V4L2_MEMORY_MMAP;
        xioctl(ctx->fd, VIDIOC_REQBUFS, &req);

        close(ctx->fd);
        ctx->fd = -1;
    }
}
