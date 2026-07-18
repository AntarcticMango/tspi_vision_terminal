#include "http_control_server.h"
#include "http_control_page.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#define HTTP_REQUEST_MAX 4096
#define HTTP_BODY_MAX 4096
#define HTTP_DISCONNECT_PREFIX "/control/client/disconnect/"

static int valid_session_id(const char *session_id)
{
    size_t length;
    if (!session_id) return 0;
    length = strlen(session_id);
    if (length == 0 || length >= sizeof(((rtsp_h264_client_info_t *)0)->session_id)) {
        return 0;
    }
    for (size_t i = 0; i < length; i++) {
        unsigned char ch = (unsigned char)session_id[i];
        if (!isalnum(ch) && ch != '_' && ch != '-') return 0;
    }
    return 1;
}

/* 循环发送完整缓冲区，处理短写和 EINTR；HTTP 响应统一使用 Connection: close。 */
static int send_all(int fd, const char *data, size_t size)
{
    while (size > 0) {
        ssize_t sent = send(fd, data, size, MSG_NOSIGNAL);
        if (sent < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (sent == 0) return -1;
        data += sent;
        size -= (size_t)sent;
    }
    return 0;
}

/* 组装最小合法 HTTP/1.1 响应头，并发送指定类型的 body。 */
static void send_response_data(int fd, int code, const char *reason,
                               const char *content_type,
                               const void *body, size_t body_len)
{
    char header[512];
    int length = snprintf(header, sizeof(header),
                          "HTTP/1.1 %d %s\r\n"
                          "Content-Type: %s\r\n"
                          "Content-Length: %zu\r\n"
                          "Connection: close\r\n"
                          "Cache-Control: no-store\r\n\r\n",
                          code, reason, content_type, body_len);
    if (length > 0 && (size_t)length < sizeof(header)) {
        send_all(fd, header, (size_t)length);
        send_all(fd, body, body_len);
    }
}

static void send_response(int fd, int code, const char *reason,
                          const char *content_type, const char *body)
{
    send_response_data(fd, code, reason, content_type, body, strlen(body));
}

static void send_json(int fd, int code, const char *reason, const char *body)
{
    send_response(fd, code, reason, "application/json; charset=utf-8", body);
}

static void json_escape(const char *input, char *output, size_t output_size)
{
    size_t used = 0;
    if (!output || output_size == 0) return;
    while (input && *input && used + 1 < output_size) {
        unsigned char ch = (unsigned char)*input++;
        if ((ch == '"' || ch == '\\') && used + 2 < output_size) {
            output[used++] = '\\';
            output[used++] = (char)ch;
        } else if (ch >= 0x20) {
            output[used++] = (char)ch;
        }
    }
    output[used] = '\0';
}

static void read_clients_snapshot(http_control_server_t *server,
                                  rtsp_h264_clients_snapshot_t *snapshot)
{
    memset(snapshot, 0, sizeof(*snapshot));
    if (server->clients_snapshot) {
        server->clients_snapshot(server->control_opaque, snapshot);
    }
}

/* 读取统一 stats 的一致性快照，手写固定结构 JSON，避免引入额外 JSON 库。 */
static void handle_status(http_control_server_t *server, int fd)
{
    app_stats_snapshot_t s;
    char body[HTTP_BODY_MAX];
    char recording_path[APP_STATS_PATH_MAX * 2];
    rtsp_h264_clients_snapshot_t clients;
    system_metrics_snapshot_t system;
    app_stats_snapshot(server->stats, &s);
    read_clients_snapshot(server, &clients);
    system_metrics_sample(&server->system_metrics, &system);
    json_escape(s.recording_path, recording_path, sizeof(recording_path));
    snprintf(body, sizeof(body),
             "{\n"
             "  \"uptime_seconds\": %.3f,\n"
             "  \"capture\": {\"frames\": %lu, \"bytes\": %lu},\n"
             "  \"queue\": {\"depth\": %d, \"dropped\": %lu},\n"
             "  \"encode\": {\"enabled\": %s, \"frames_in\": %lu, \"packets_out\": %lu, \"errors\": %lu},\n"
             "  \"rtsp\": {\"enabled\": %s, \"active_clients\": %d, \"playing_clients\": %d, \"max_clients\": %d},\n"
             "  \"rtp\": {\"packets_sent\": %lu},\n"
             "  \"system\": {\"cpu_valid\": %s, \"cpu_usage_percent\": %.2f, \"memory_valid\": %s, \"memory_available_bytes\": %llu, \"memory_total_bytes\": %llu, \"network_valid\": %s, \"network_download_bytes_per_second\": %.2f, \"network_upload_bytes_per_second\": %.2f},\n"
             "  \"recording\": {\"active\": %s, \"bytes\": %lu, \"packets\": %lu, \"dropped\": %lu, \"files\": %lu, \"path\": \"%s\"},\n"
             "  \"preview\": {\"enabled\": %s, \"frames\": %lu, \"errors\": %lu, \"width\": %d, \"height\": %d, \"age_ms\": %ld},\n"
             "  \"control_idr_requests\": %lu,\n"
             "  \"control_restart_requests\": %lu\n"
             "}\n",
             s.uptime_seconds, s.capture_frames, s.capture_bytes,
             s.queue_depth, s.queue_dropped,
             s.encode_enabled ? "true" : "false", s.encode_frames_in,
             s.encode_packets_out, s.encode_errors,
             s.rtsp_enabled ? "true" : "false", clients.active_clients,
             clients.playing_clients, clients.capacity, s.rtp_packets_sent,
             system.cpu_valid ? "true" : "false", system.cpu_usage_percent,
             system.memory_valid ? "true" : "false",
             (unsigned long long)system.memory_available_bytes,
             (unsigned long long)system.memory_total_bytes,
             system.network_valid ? "true" : "false",
             system.network_download_bytes_per_second,
             system.network_upload_bytes_per_second,
             s.recording_active ? "true" : "false", s.recording_bytes,
             s.recording_packets, s.recording_dropped, s.recording_files,
             recording_path, s.preview_enabled ? "true" : "false",
             s.preview_frames, s.preview_errors, s.preview_width,
             s.preview_height, s.preview_age_ms,
             s.control_idr_requests, s.control_restart_requests);
    send_json(fd, 200, "OK", body);
}

static void handle_clients(http_control_server_t *server, int fd)
{
    rtsp_h264_clients_snapshot_t snapshot;
    char body[8192];
    size_t used = 0;
    int written;

    read_clients_snapshot(server, &snapshot);
    written = snprintf(body, sizeof(body),
                       "{\"active\":%d,\"playing\":%d,\"capacity\":%d,\"clients\":[",
                       snapshot.active_clients, snapshot.playing_clients,
                       snapshot.capacity);
    if (written < 0 || (size_t)written >= sizeof(body)) {
        send_json(fd, 500, "Internal Server Error", "{\"ok\":false,\"error\":\"response_too_large\"}\n");
        return;
    }
    used = (size_t)written;
    for (int i = 0; i < snapshot.client_count; i++) {
        const rtsp_h264_client_info_t *client = &snapshot.clients[i];
        written = snprintf(body + used, sizeof(body) - used,
                           "%s{\"ip\":\"%s\",\"rtsp_port\":%u,\"session\":\"%s\","
                           "\"state\":\"%s\",\"rtp_port\":%u,\"rtp_packets_sent\":%lu,"
                           "\"connected_at_unix\":%lld,\"connected_seconds\":%.3f}",
                           i ? "," : "", client->ip,
                           (unsigned int)client->rtsp_port, client->session_id,
                           client->state, (unsigned int)client->rtp_port,
                           client->rtp_packets_sent,
                           (long long)client->connected_at_unix,
                           client->connected_seconds);
        if (written < 0 || (size_t)written >= sizeof(body) - used) {
            send_json(fd, 500, "Internal Server Error", "{\"ok\":false,\"error\":\"response_too_large\"}\n");
            return;
        }
        used += (size_t)written;
    }
    snprintf(body + used, sizeof(body) - used, "]}\n");
    send_json(fd, 200, "OK", body);
}

/*
 * 处理单个短连接请求。
 * 当前只解析请求行中的 method/path，不处理请求体和持久连接，适合设备侧小型
 * 控制面；支持控制台首页、GET /status、GET /clients、GET /snapshot.jpg、控制命令、
 * 404、405 和基础 400 响应。
 */
static void handle_client(http_control_server_t *server, int fd)
{
    char request[HTTP_REQUEST_MAX + 1];
    char method[16];
    char path[512];
    ssize_t received = recv(fd, request, HTTP_REQUEST_MAX, 0);
    if (received <= 0) return;
    request[received] = '\0';

    if (sscanf(request, "%15s %511s", method, path) != 2) {
        send_json(fd, 400, "Bad Request", "{\"ok\":false,\"error\":\"bad_request\"}\n");
        return;
    }
    {
        char *query = strchr(path, '?');
        if (query) *query = '\0';
    }

    if (strcmp(path, "/") == 0) {
        if (strcmp(method, "GET") != 0) {
            send_json(fd, 405, "Method Not Allowed", "{\"ok\":false,\"error\":\"method_not_allowed\"}\n");
        } else {
            send_response(fd, 200, "OK", "text/html; charset=utf-8", http_control_page_html);
        }
        return;
    }

    if (strcmp(path, "/status") == 0) {
        if (strcmp(method, "GET") != 0) {
            send_json(fd, 405, "Method Not Allowed", "{\"ok\":false,\"error\":\"method_not_allowed\"}\n");
        } else {
            handle_status(server, fd);
        }
        return;
    }

    if (strcmp(path, "/clients") == 0) {
        if (strcmp(method, "GET") != 0) {
            send_json(fd, 405, "Method Not Allowed", "{\"ok\":false,\"error\":\"method_not_allowed\"}\n");
        } else {
            handle_clients(server, fd);
        }
        return;
    }

    if (strcmp(path, "/snapshot.jpg") == 0) {
        if (strcmp(method, "GET") != 0) {
            send_json(fd, 405, "Method Not Allowed", "{\"ok\":false,\"error\":\"method_not_allowed\"}\n");
            return;
        }
#ifdef ENABLE_JPEG_PREVIEW
        {
            uint8_t *jpeg = NULL;
            size_t jpeg_size = 0;
            if (!server->preview ||
                jpeg_preview_copy_snapshot(server->preview, &jpeg, &jpeg_size, NULL) < 0) {
                send_json(fd, 503, "Service Unavailable", "{\"ok\":false,\"error\":\"snapshot_unavailable\"}\n");
                return;
            }
            send_response_data(fd, 200, "OK", "image/jpeg", jpeg, jpeg_size);
            free(jpeg);
        }
#else
        send_json(fd, 503, "Service Unavailable", "{\"ok\":false,\"error\":\"preview_not_built\"}\n");
#endif
        return;
    }

    if (strcmp(path, "/control/idr") == 0) {
        char body[256];
        unsigned long count;
        if (strcmp(method, "POST") != 0) {
            send_json(fd, 405, "Method Not Allowed", "{\"ok\":false,\"error\":\"method_not_allowed\"}\n");
            return;
        }
        if (!server->request_idr || server->request_idr(server->control_opaque) < 0) {
            send_json(fd, 503, "Service Unavailable", "{\"ok\":false,\"error\":\"encoder_unavailable\"}\n");
            return;
        }
        count = app_stats_record_idr_request(server->stats);
        fprintf(stderr, "http_control: request_idr accepted, control_idr_requests=%lu\n", count);
        snprintf(body, sizeof(body),
                 "{\"ok\":true,\"command\":\"request_idr\",\"control_idr_requests\":%lu}\n",
                 count);
        send_json(fd, 200, "OK", body);
        return;
    }

    if (strcmp(path, "/control/record/start") == 0 ||
        strcmp(path, "/control/record/stop") == 0) {
        int starting = strcmp(path, "/control/record/start") == 0;
        http_control_command_fn command = starting ? server->start_recording : server->stop_recording;
        app_stats_snapshot_t s;
        char escaped_path[APP_STATS_PATH_MAX * 2];
        char body[1400];
        if (strcmp(method, "POST") != 0) {
            send_json(fd, 405, "Method Not Allowed", "{\"ok\":false,\"error\":\"method_not_allowed\"}\n");
            return;
        }
        if (!command || command(server->control_opaque) < 0) {
            send_json(fd, 503, "Service Unavailable", "{\"ok\":false,\"error\":\"recording_unavailable\"}\n");
            return;
        }
        app_stats_snapshot(server->stats, &s);
        json_escape(s.recording_path, escaped_path, sizeof(escaped_path));
        snprintf(body, sizeof(body),
                 "{\"ok\":true,\"recording\":%s,\"path\":\"%s\"}\n",
                 s.recording_active ? "true" : "false", escaped_path);
        send_json(fd, 200, "OK", body);
        return;
    }

    if (strcmp(path, "/control/stream/restart") == 0) {
        unsigned long count;
        char body[256];
        if (strcmp(method, "POST") != 0) {
            send_json(fd, 405, "Method Not Allowed", "{\"ok\":false,\"error\":\"method_not_allowed\"}\n");
            return;
        }
        if (!server->restart_stream || server->restart_stream(server->control_opaque) < 0) {
            send_json(fd, 503, "Service Unavailable", "{\"ok\":false,\"error\":\"stream_unavailable\"}\n");
            return;
        }
        count = app_stats_record_restart_request(server->stats);
        snprintf(body, sizeof(body),
                 "{\"ok\":true,\"command\":\"restart_stream\",\"control_restart_requests\":%lu}\n",
                 count);
        send_json(fd, 200, "OK", body);
        return;
    }

    if (strncmp(path, HTTP_DISCONNECT_PREFIX,
                strlen(HTTP_DISCONNECT_PREFIX)) == 0) {
        const char *session_id = path + strlen(HTTP_DISCONNECT_PREFIX);
        int result;
        char body[256];
        if (strcmp(method, "POST") != 0) {
            send_json(fd, 405, "Method Not Allowed", "{\"ok\":false,\"error\":\"method_not_allowed\"}\n");
            return;
        }
        if (!valid_session_id(session_id)) {
            send_json(fd, 400, "Bad Request", "{\"ok\":false,\"error\":\"invalid_session\"}\n");
            return;
        }
        if (!server->disconnect_rtsp_client) {
            send_json(fd, 503, "Service Unavailable", "{\"ok\":false,\"error\":\"rtsp_unavailable\"}\n");
            return;
        }
        result = server->disconnect_rtsp_client(server->control_opaque, session_id);
        if (result == RTSP_H264_CLIENT_NOT_FOUND) {
            send_json(fd, 404, "Not Found", "{\"ok\":false,\"error\":\"client_not_found\"}\n");
            return;
        }
        if (result < 0) {
            send_json(fd, 503, "Service Unavailable", "{\"ok\":false,\"error\":\"disconnect_failed\"}\n");
            return;
        }
        fprintf(stderr, "http_control: disconnected RTSP client session=%s\n", session_id);
        snprintf(body, sizeof(body),
                 "{\"ok\":true,\"disconnected\":true,\"session\":\"%s\"}\n",
                 session_id);
        send_json(fd, 200, "OK", body);
        return;
    }

    send_json(fd, 404, "Not Found", "{\"ok\":false,\"error\":\"not_found\"}\n");
}

/*
 * 后台服务线程：串行 accept 和处理短连接。
 * 客户端 socket 设置收发超时，避免半连接长期阻塞程序的优雅退出。
 */
static void *server_thread(void *opaque)
{
    http_control_server_t *server = opaque;
    while (atomic_load(&server->running)) {
        int fd = accept(server->listen_fd, NULL, NULL);
        if (fd < 0) {
            if (errno == EINTR) continue;
            if (!atomic_load(&server->running) || errno == EBADF || errno == EINVAL) break;
            continue;
        }
        {
            struct timeval timeout = {.tv_sec = 2, .tv_usec = 0};
            setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
            setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
        }
        handle_client(server, fd);
        close(fd);
    }
    return NULL;
}

/*
 * 创建绑定到 0.0.0.0:<port> 的监听 socket，并启动 HTTP 后台线程。
 * server 不接管 stats、回调上下文的所有权，调用者需在 stop 后再销毁它们。
 */
int http_control_server_start(http_control_server_t *server,
                              const http_control_server_config_t *cfg)
{
    struct sockaddr_in addr;
    int reuse = 1;
    if (!server || !cfg || !cfg->stats || cfg->port <= 0 || cfg->port > 65535) return -1;
    memset(server, 0, sizeof(*server));
    server->listen_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (server->listen_fd < 0) return -1;
    setsockopt(server->listen_fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons((uint16_t)cfg->port);
    if (bind(server->listen_fd, (struct sockaddr *)&addr, sizeof(addr)) < 0 ||
        listen(server->listen_fd, 8) < 0) {
        close(server->listen_fd);
        server->listen_fd = -1;
        return -1;
    }
    server->port = cfg->port;
    server->stats = cfg->stats;
    server->request_idr = cfg->request_idr;
    server->start_recording = cfg->start_recording;
    server->stop_recording = cfg->stop_recording;
    server->restart_stream = cfg->restart_stream;
    server->control_opaque = cfg->control_opaque;
    server->clients_snapshot = cfg->clients_snapshot;
    server->disconnect_rtsp_client = cfg->disconnect_rtsp_client;
    system_metrics_init(&server->system_metrics);
    {
        system_metrics_snapshot_t initial_system_metrics;
        /* 预先建立 CPU 计数基线，让第一次浏览器轮询即可得到区间负载。 */
        system_metrics_sample(&server->system_metrics, &initial_system_metrics);
    }
#ifdef ENABLE_JPEG_PREVIEW
    server->preview = cfg->preview;
#endif
    atomic_init(&server->running, 1);
    if (pthread_create(&server->thread, NULL, server_thread, server) != 0) {
        close(server->listen_fd);
        server->listen_fd = -1;
        atomic_store(&server->running, 0);
        return -1;
    }
    fprintf(stderr, "http_control: listening on 0.0.0.0:%d\n", server->port);
    return 0;
}

/*
 * 原子清除运行标志，通过 shutdown/close 唤醒阻塞的 accept，最后 join 线程。
 * stop 返回后 HTTP 线程不会再访问 stats 或编码器回调上下文。
 */
void http_control_server_stop(http_control_server_t *server)
{
    if (!server || !atomic_load(&server->running)) return;
    atomic_store(&server->running, 0);
    shutdown(server->listen_fd, SHUT_RDWR);
    close(server->listen_fd);
    server->listen_fd = -1;
    pthread_join(server->thread, NULL);
    fprintf(stderr, "http_control: stopped\n");
}
