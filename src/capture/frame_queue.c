#include "capture/frame_queue.h"

#include <errno.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/*
 * frame_queue
 * 固定容量的线程安全环形队列。
 *
 * head 指向下一帧消费位置，tail 指向下一帧写入位置；count 记录当前帧数。
 * 队列满时 push 会释放 head 位置的旧帧并前移 head，保证实时链路优先保留新帧。
 */
struct frame_queue {
    /* 环形数组，每个元素持有一帧 video_frame_t 的所有权。 */
    video_frame_t *items;
    /* items 可容纳的最大帧数。 */
    int capacity;
    /* 当前队列中有效帧数量。 */
    int count;
    /* 下一次 pop 的数组下标。 */
    int head;
    /* 下一次 push 的数组下标。 */
    int tail;
    /* 停止标志，置位后 push 拒绝新帧，pop 在取空后返回 STOPPED。 */
    int stopped;
    /* 因队列满而主动丢弃的帧数统计。 */
    unsigned long dropped;

    /* 保护队列状态的互斥锁。 */
    pthread_mutex_t mutex;
    /* 队列非空或停止时唤醒消费者。 */
    pthread_cond_t not_empty;
};

/*
 * make_abs_timespec
 * 根据当前 CLOCK_REALTIME 计算 pthread_cond_timedwait 需要的绝对超时时间。
 *
 * 参数:
 *   ts         输出参数，保存计算出的绝对超时时间。
 *   timeout_ms 相对当前时间的超时时长，单位毫秒。
 *
 * 返回值:
 *   无。
 */
static void make_abs_timespec(struct timespec *ts, int timeout_ms)
{
    clock_gettime(CLOCK_REALTIME, ts);

    ts->tv_sec += timeout_ms / 1000;
    ts->tv_nsec += (long)(timeout_ms % 1000) * 1000000L;

    if (ts->tv_nsec >= 1000000000L) {
        ts->tv_sec += 1;
        ts->tv_nsec -= 1000000000L;
    }
}

/*
 * video_frame_free
 * 释放一帧的数据内存，并清空结构体，避免重复释放和悬空字段。
 *
 * 参数:
 *   frame 要释放的帧描述结构。函数只释放 frame->data，不释放 frame 本身。
 *
 * 返回值:
 *   无。
 */
void video_frame_free(video_frame_t *frame)
{
    if (!frame) {
        return;
    }
    //frame可能是临时变量（栈里），不是malloc（堆里）的
    free(frame->data);
    //frame->data = NULL 避免free后产生的悬空指针
    memset(frame, 0, sizeof(*frame));
}

/*
 * frame_queue_create
 * 分配并初始化固定容量帧队列，包括环形数组、互斥锁和条件变量。
 *
 * 参数:
 *   out_queue 输出参数，成功时写入新创建的队列指针。
 *   capacity  队列容量，表示最多缓存多少帧，必须大于 0。
 *
 * 返回值:
 *   0  表示创建成功。
 *  -1  表示参数非法或内存分配失败。
 */
int frame_queue_create(frame_queue_t **out_queue, int capacity)
{
    if (!out_queue || capacity <= 0) {
        return -1;
    }

    frame_queue_t *queue = calloc(1, sizeof(*queue));
    if (!queue) {
        return -1;
    }

    queue->items = calloc((size_t)capacity, sizeof(video_frame_t));
    if (!queue->items) {
        free(queue);
        return -1;
    }

    queue->capacity = capacity;

    pthread_mutex_init(&queue->mutex, NULL);
    pthread_cond_init(&queue->not_empty, NULL);

    *out_queue = queue;
    return 0;
}

/*
 * frame_queue_destroy
 * 释放队列对象。销毁前会释放队列中所有尚未弹出的帧数据。
 *
 * 参数:
 *   queue 要销毁的队列。传入 NULL 时函数直接返回。
 *
 * 返回值:
 *   无。
 *
 * 注意:
 *   调用前应确保没有其他线程继续 push/pop 这个队列。
 */
void frame_queue_destroy(frame_queue_t *queue)
{
    if (!queue) {
        return;
    }

    pthread_mutex_lock(&queue->mutex);
    for (int i = 0; i < queue->capacity; i++) {
        video_frame_free(&queue->items[i]);
    }
    pthread_mutex_unlock(&queue->mutex);

    pthread_cond_destroy(&queue->not_empty);
    pthread_mutex_destroy(&queue->mutex);

    free(queue->items);
    free(queue);
}

/*
 * frame_queue_push
 * 将一帧放入队列，并接管 frame->data 所有权。
 *
 * 队列满时丢弃最旧帧，再写入最新帧，避免消费者慢时延迟无限堆积。
 *
 * 参数:
 *   queue 目标帧队列。
 *   frame 要入队的帧。成功后 frame->data 所有权转移给队列，frame 会被清空。
 *
 * 返回值:
 *   FRAME_QUEUE_OK      入队成功。
 *   FRAME_QUEUE_STOPPED 队列已经停止，拒绝接收新帧。
 *  -1                  参数非法，例如 queue/frame 为空或 frame->data 为空。
 */
int frame_queue_push(frame_queue_t *queue, video_frame_t *frame)
{
    if (!queue || !frame || !frame->data || frame->size == 0) {
        return -1;
    }

    pthread_mutex_lock(&queue->mutex);

    if (queue->stopped) {
        pthread_mutex_unlock(&queue->mutex);
        return FRAME_QUEUE_STOPPED;
    }

    if (queue->count == queue->capacity) {
        video_frame_free(&queue->items[queue->head]);
        queue->head = (queue->head + 1) % queue->capacity;
        queue->count--;
        queue->dropped++;
    }

    queue->items[queue->tail] = *frame;
    memset(frame, 0, sizeof(*frame));

    queue->tail = (queue->tail + 1) % queue->capacity;
    queue->count++;

    pthread_cond_signal(&queue->not_empty);
    pthread_mutex_unlock(&queue->mutex);

    return FRAME_QUEUE_OK;
}

/*
 * frame_queue_pop_timeout
 * 从队列取出一帧；队列为空时按 timeout_ms 等待。
 *
 * timeout_ms < 0 表示一直等待；timeout_ms >= 0 表示限时等待。
 * 成功后 out_frame 接管帧数据所有权，调用者用完后调用 video_frame_free。
 *
 * 参数:
 *   queue      源帧队列。
 *   out_frame  输出参数，成功时保存取出的帧。
 *   timeout_ms 等待超时时间，单位毫秒；小于 0 表示一直等待。
 *
 * 返回值:
 *   FRAME_QUEUE_OK      成功取到一帧。
 *   FRAME_QUEUE_TIMEOUT 在指定时间内没有等到帧。
 *   FRAME_QUEUE_STOPPED 队列已停止且没有剩余帧，或参数非法。
 */
int frame_queue_pop_timeout(frame_queue_t *queue, video_frame_t *out_frame, int timeout_ms)
{
    if (!queue || !out_frame) {
        return FRAME_QUEUE_STOPPED;
    }

    memset(out_frame, 0, sizeof(*out_frame));

    pthread_mutex_lock(&queue->mutex);

    while (queue->count == 0 && !queue->stopped) {
        if (timeout_ms < 0) {
            pthread_cond_wait(&queue->not_empty, &queue->mutex);
        } else {
            struct timespec ts;
            make_abs_timespec(&ts, timeout_ms);

            int ret = pthread_cond_timedwait(&queue->not_empty, &queue->mutex, &ts);
            if (ret == ETIMEDOUT) {
                pthread_mutex_unlock(&queue->mutex);
                return FRAME_QUEUE_TIMEOUT;
            }
        }
    }

    if (queue->count == 0 && queue->stopped) {
        pthread_mutex_unlock(&queue->mutex);
        return FRAME_QUEUE_STOPPED;
    }

    *out_frame = queue->items[queue->head];
    memset(&queue->items[queue->head], 0, sizeof(video_frame_t));

    queue->head = (queue->head + 1) % queue->capacity;
    queue->count--;

    pthread_mutex_unlock(&queue->mutex);
    return FRAME_QUEUE_OK;
}

/*
 * frame_queue_stop
 * 将队列置为停止状态，并唤醒等待中的消费者。
 *
 * 参数:
 *   queue 要停止的队列。传入 NULL 时函数直接返回。
 *
 * 返回值:
 *   无。
 *
 * 行为:
 *   停止后新的 push 会被拒绝；已有帧仍可继续 pop，直到队列为空。
 */
void frame_queue_stop(frame_queue_t *queue)
{
    if (!queue) {
        return;
    }

    pthread_mutex_lock(&queue->mutex);
    queue->stopped = 1;
    pthread_cond_broadcast(&queue->not_empty);
    pthread_mutex_unlock(&queue->mutex);
}

/*
 * frame_queue_size
 * 线程安全读取当前队列中的帧数。
 *
 * 参数:
 *   queue 要查询的队列。
 *
 * 返回值:
 *   当前队列中等待消费的帧数；queue 为 NULL 时返回 0。
 */
int frame_queue_size(frame_queue_t *queue)
{
    if (!queue) {
        return 0;
    }

    pthread_mutex_lock(&queue->mutex);
    int count = queue->count;
    pthread_mutex_unlock(&queue->mutex);

    return count;
}

/*
 * frame_queue_dropped_count
 * 线程安全读取队列满时丢弃旧帧的累计次数。
 *
 * 参数:
 *   queue 要查询的队列。
 *
 * 返回值:
 *   因队列满而丢弃的累计帧数；queue 为 NULL 时返回 0。
 */
unsigned long frame_queue_dropped_count(frame_queue_t *queue)
{
    if (!queue) {
        return 0;
    }

    pthread_mutex_lock(&queue->mutex);
    unsigned long dropped = queue->dropped;
    pthread_mutex_unlock(&queue->mutex);

    return dropped;
}
