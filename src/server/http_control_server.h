#ifndef HTTP_CONTROL_SERVER_H
#define HTTP_CONTROL_SERVER_H

#include "common/app_stats.h"
#include "capture/camera_controls.h"
#include "streaming/rtsp_h264_server.h"
#include "common/system_metrics.h"
#ifdef ENABLE_JPEG_PREVIEW
#include "preview/jpeg_preview.h"
#endif

#include <pthread.h>
#include <stdatomic.h>

/*
 * HTTP 控制命令回调。
 * HTTP 模块只负责解析命令，不依赖具体编码器；返回 0 表示命令已接受，
 * 返回负值表示编码链路不可用，HTTP 层据此响应 503。
 */
typedef int (*http_control_command_fn)(void *opaque);
typedef int (*http_clients_snapshot_fn)(void *opaque,
                                        rtsp_h264_clients_snapshot_t *snapshot);
typedef int (*http_disconnect_client_fn)(void *opaque, const char *session_id);
typedef int (*http_record_directory_fn)(void *opaque, const char *target_id);
typedef int (*http_record_path_validator_fn)(const char *directory,
                                             void *opaque);
typedef struct http_storage_status {
    int mounted;
    uint64_t total_bytes;
    uint64_t available_bytes;
    int full_policy;
    uint64_t minimum_free_bytes;
    int stopped_by_space;
    char mount_point[APP_STATS_PATH_MAX];
    char recording_location[APP_STATS_PATH_MAX];
} http_storage_status_t;
typedef int (*http_storage_snapshot_fn)(void *opaque,
                                        http_storage_status_t *status);
typedef int (*http_storage_policy_fn)(void *opaque, int full_policy,
                                      uint64_t minimum_free_bytes);
typedef int (*http_camera_controls_snapshot_fn)(
    void *opaque, camera_controls_snapshot_t *snapshot);
typedef int (*http_camera_control_update_fn)(
    void *opaque, const camera_control_update_t *update);

#define HTTP_RECORD_DIRECTORY_BUSY (-2)
#define HTTP_RECORD_DIRECTORY_UNKNOWN (-3)
#define HTTP_RECORD_DIRECTORY_UNAVAILABLE (-4)
#define HTTP_STORAGE_BUSY (-2)
#define HTTP_STORAGE_UNAVAILABLE (-3)

/* HTTP server 启动配置，调用 start 后其中的指针必须保持有效直到 stop 返回。 */
typedef struct http_control_server_config {
    /* TCP 监听端口，合法范围 1~65535。 */
    int port;
    /* GET /status 使用的线程安全统一统计对象，不可为 NULL。 */
    app_stats_t *stats;
    /* POST /control/idr 使用的可选回调；NULL 表示编码器不可用。 */
    http_control_command_fn request_idr;
    http_control_command_fn start_recording;
    http_control_command_fn stop_recording;
    http_record_directory_fn set_record_directory;
    /* 文件列表、下载、删除和恢复前复用录像存储校验。 */
    http_record_path_validator_fn validate_record_path;
    void *record_path_validator_opaque;
    http_storage_snapshot_fn storage_snapshot;
    http_storage_policy_fn set_storage_policy;
    http_control_command_fn eject_storage;
    http_control_command_fn restart_stream;
    void *control_opaque;
    /* 摄像头控制节点具有独立生命周期，不复用编码/录像 opaque。 */
    http_camera_controls_snapshot_fn camera_controls_snapshot;
    http_camera_control_update_fn camera_control_update;
    void *camera_control_opaque;
    /* GET /clients 和 /status 的 RTSP 客户端计数来源；NULL 返回空列表。 */
    http_clients_snapshot_fn clients_snapshot;
    /* 按 Session 断开 RTSP 客户端；返回 -2 表示该 Session 已不在线。 */
    http_disconnect_client_fn disconnect_rtsp_client;
#ifdef ENABLE_JPEG_PREVIEW
    jpeg_preview_t *preview;
#endif
} http_control_server_config_t;

/* HTTP server 运行态，由 start/stop 管理，上层不应直接修改字段。 */
typedef struct http_control_server {
    /* 监听 socket；未创建或已关闭时为 -1。 */
    int listen_fd;
    int port;
    /* 主线程与 HTTP 线程共享的退出标志。 */
    atomic_int running;
    pthread_t thread;
    /* 每个 HTTP 连接独立处理，避免 MP4 下载阻塞状态和控制请求。 */
    pthread_mutex_t workers_mutex;
    pthread_cond_t workers_drained;
    int workers_sync_initialized;
    int active_workers;
    /* 外部对象均不转移所有权，必须比 HTTP 线程存活更久。 */
    app_stats_t *stats;
    http_control_command_fn request_idr;
    http_control_command_fn start_recording;
    http_control_command_fn stop_recording;
    http_record_directory_fn set_record_directory;
    http_record_path_validator_fn validate_record_path;
    void *record_path_validator_opaque;
    http_storage_snapshot_fn storage_snapshot;
    http_storage_policy_fn set_storage_policy;
    http_control_command_fn eject_storage;
    http_control_command_fn restart_stream;
    void *control_opaque;
    http_camera_controls_snapshot_fn camera_controls_snapshot;
    http_camera_control_update_fn camera_control_update;
    void *camera_control_opaque;
    http_clients_snapshot_fn clients_snapshot;
    http_disconnect_client_fn disconnect_rtsp_client;
    /* HTTP 工作线程共享采样器，使用独立 mutex 保证相邻采样一致。 */
    system_metrics_t system_metrics;
    pthread_mutex_t system_metrics_mutex;
    int system_metrics_mutex_initialized;
#ifdef ENABLE_JPEG_PREVIEW
    jpeg_preview_t *preview;
#endif
} http_control_server_t;

/* 创建监听 socket 并启动后台 HTTP 线程。 */
int http_control_server_start(http_control_server_t *server,
                              const http_control_server_config_t *cfg);
/* 唤醒并等待 HTTP 线程退出，然后释放监听 socket；可用于正常退出清理。 */
void http_control_server_stop(http_control_server_t *server);

#endif
