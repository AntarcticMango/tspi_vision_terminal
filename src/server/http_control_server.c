#include "server/http_control_server.h"
#include "common/utils.h"
#include "server/http_control_page.h"
#include "common/logger.h"
#include "recording/recording_catalog.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <strings.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>

#define HTTP_REQUEST_MAX 4096
#define HTTP_BODY_MAX 8192
#define HTTP_MAX_WORKERS 16
#define HTTP_DISCONNECT_PREFIX "/control/client/disconnect/"
#define HTTP_RECORD_DIRECTORY_PREFIX "/control/record/directory/"
#define HTTP_RECORDING_FILE_PREFIX "/recordings/file/"
#define HTTP_RECORDING_DOWNLOAD_PREFIX "/recordings/download/"
#define HTTP_RECORDING_DELETE_PREFIX "/control/recordings/delete/"
#define HTTP_RECORDING_RECOVER_PREFIX "/control/recordings/recover/"
#define HTTP_STORAGE_POLICY_PREFIX "/control/storage/policy/"
#define HTTP_CAMERA_CONTROL_PREFIX "/control/camera/"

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

static int append_format(char *buffer, size_t capacity, size_t *used,
                         const char *format, ...)
{
    va_list arguments;
    int written;
    if (!buffer || !used || *used >= capacity) return -1;
    va_start(arguments, format);
    written = vsnprintf(buffer + *used, capacity - *used, format, arguments);
    va_end(arguments);
    if (written < 0 || (size_t)written >= capacity - *used) return -1;
    *used += (size_t)written;
    return 0;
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


static const char *path_basename(const char *path)
{
    const char *slash;
    if (!path) return "";
    slash = strrchr(path, '/');
    return slash ? slash + 1 : path;
}

static int is_active_recording_part(const app_stats_snapshot_t *snapshot,
                                    const char *name)
{
    char active_part[RECORDING_CATALOG_NAME_MAX];
    if (!snapshot->recording_active || !snapshot->recording_path[0]) return 0;
    snprintf(active_part, sizeof(active_part), "%.154s.part",
             path_basename(snapshot->recording_path));
    return strcmp(active_part, name) == 0;
}

static int recording_path_is_available(http_control_server_t *server,
                                       const char *directory)
{
    return directory && directory[0] &&
           (!server->validate_record_path ||
            server->validate_record_path(
                directory, server->record_path_validator_opaque) >= 0);
}

static void handle_recordings(http_control_server_t *server, int fd)
{
    app_stats_snapshot_t stats;
    recording_catalog_snapshot_t catalog;
    char escaped_directory[APP_STATS_PATH_MAX * 2];
    char *body;
    size_t capacity = 196608;
    size_t used = 0;
    int failed = 0;

    app_stats_snapshot(server->stats, &stats);
    if (!stats.recording_directory[0]) {
        send_json(fd, 200, "OK",
                  "{\"directory\":\"\",\"files\":[],\"abnormal\":[]}\n");
        return;
    }
    if (!recording_path_is_available(server, stats.recording_directory) ||
        recording_catalog_list(stats.recording_directory,
                               stats.recording_active
                                   ? stats.recording_path : NULL,
                               &catalog) < 0) {
        send_json(fd, 503, "Service Unavailable",
                  "{\"ok\":false,\"error\":\"storage_unavailable\"}\n");
        return;
    }
    body = malloc(capacity);
    if (!body) {
        send_json(fd, 500, "Internal Server Error",
                  "{\"ok\":false,\"error\":\"out_of_memory\"}\n");
        return;
    }
    json_escape(stats.recording_directory, escaped_directory,
                sizeof(escaped_directory));
    failed |= append_format(body, capacity, &used,
                            "{\"directory\":\"%s\",\"files\":[",
                            escaped_directory) < 0;
    for (int i = 0; !failed && i < catalog.file_count; i++) {
        const recording_catalog_entry_t *entry = &catalog.files[i];
        failed |= append_format(
            body, capacity, &used,
            "%s{\"name\":\"%s\",\"size_bytes\":%llu,"
            "\"modified_at_unix\":%lld,\"playable\":%s}",
            i ? "," : "", entry->name,
            (unsigned long long)entry->size_bytes,
            (long long)entry->modified_at_unix,
            entry->playable ? "true" : "false") < 0;
    }
    failed |= append_format(body, capacity, &used, "],\"abnormal\":[") < 0;
    for (int i = 0; !failed && i < catalog.abnormal_count; i++) {
        const recording_catalog_entry_t *entry = &catalog.abnormal[i];
        failed |= append_format(
            body, capacity, &used,
            "%s{\"name\":\"%s\",\"size_bytes\":%llu,"
            "\"modified_at_unix\":%lld,\"recoverable\":%s}",
            i ? "," : "", entry->name,
            (unsigned long long)entry->size_bytes,
            (long long)entry->modified_at_unix,
            entry->recoverable ? "true" : "false") < 0;
    }
    failed |= append_format(body, capacity, &used, "]}\n") < 0;
    if (failed) {
        send_json(fd, 500, "Internal Server Error",
                  "{\"ok\":false,\"error\":\"response_too_large\"}\n");
    } else {
        send_response_data(fd, 200, "OK",
                           "application/json; charset=utf-8", body, used);
    }
    free(body);
}

static const char *find_header_value(const char *request, const char *name)
{
    const char *line = strstr(request, "\r\n");
    size_t name_length = strlen(name);
    if (!line) return NULL;
    line += 2;
    while (*line && !(line[0] == '\r' && line[1] == '\n')) {
        const char *end = strstr(line, "\r\n");
        if (!end) break;
        if ((size_t)(end - line) > name_length + 1 &&
            strncasecmp(line, name, name_length) == 0 &&
            line[name_length] == ':') {
            const char *value = line + name_length + 1;
            while (value < end && (*value == ' ' || *value == '\t')) value++;
            return value;
        }
        line = end + 2;
    }
    return NULL;
}

static int parse_byte_range(const char *request, uint64_t file_size,
                            uint64_t *start, uint64_t *end)
{
    const char *value = find_header_value(request, "Range");
    char *parse_end;
    unsigned long long first;
    unsigned long long last;

    *start = 0;
    *end = file_size ? file_size - 1 : 0;
    if (!value) return 0;
    if (strncmp(value, "bytes=", 6) != 0 || file_size == 0) return -1;
    value += 6;
    if (*value == '-') {
        last = strtoull(value + 1, &parse_end, 10);
        if (parse_end == value + 1 || last == 0) return -1;
        *start = last >= file_size ? 0 : file_size - last;
        return 1;
    }
    first = strtoull(value, &parse_end, 10);
    if (parse_end == value || first >= file_size || *parse_end != '-') return -1;
    *start = first;
    value = parse_end + 1;
    if (!isdigit((unsigned char)*value)) {
        *end = file_size - 1;
        return 1;
    }
    last = strtoull(value, &parse_end, 10);
    if (last < first) return -1;
    *end = last >= file_size ? file_size - 1 : last;
    return 1;
}

static void send_file(http_control_server_t *server, int socket_fd,
                      int file_fd, uint64_t file_size, const char *request,
                      const char *name, int download, int head_only)
{
    char header[1024];
    char buffer[65536];
    uint64_t start;
    uint64_t end;
    uint64_t remaining;
    int range = parse_byte_range(request, file_size, &start, &end);
    int length;

    if (range < 0) {
        length = snprintf(header, sizeof(header),
                          "HTTP/1.1 416 Range Not Satisfiable\r\n"
                          "Content-Range: bytes */%llu\r\n"
                          "Content-Length: 0\r\nConnection: close\r\n\r\n",
                          (unsigned long long)file_size);
        if (length > 0 && (size_t)length < sizeof(header)) {
            send_all(socket_fd, header, (size_t)length);
        }
        return;
    }
    remaining = file_size == 0 ? 0 : end - start + 1;
    /* Content-Range 和 Content-Disposition 单独拼装，保持文件名经过白名单验证。 */
    if (range) {
        length = snprintf(
            header, sizeof(header),
            "HTTP/1.1 206 Partial Content\r\n"
            "Content-Type: %s\r\nContent-Length: %llu\r\n"
            "Accept-Ranges: bytes\r\n"
            "Content-Range: bytes %llu-%llu/%llu\r\n"
            "%s%s%s"
            "Cache-Control: no-store\r\nConnection: close\r\n\r\n",
            has_suffix(name, ".mp4") ? "video/mp4" : "application/octet-stream",
            (unsigned long long)remaining,
            (unsigned long long)start, (unsigned long long)end,
            (unsigned long long)file_size,
            download ? "Content-Disposition: attachment; filename=\"" : "",
            download ? name : "", download ? "\"\r\n" : "");
    } else {
        length = snprintf(
            header, sizeof(header),
            "HTTP/1.1 200 OK\r\nContent-Type: %s\r\n"
            "Content-Length: %llu\r\nAccept-Ranges: bytes\r\n"
            "%s%s%s"
            "Cache-Control: no-store\r\nConnection: close\r\n\r\n",
            has_suffix(name, ".mp4") ? "video/mp4" : "application/octet-stream",
            (unsigned long long)remaining,
            download ? "Content-Disposition: attachment; filename=\"" : "",
            download ? name : "", download ? "\"\r\n" : "");
    }
    if (length <= 0 || (size_t)length >= sizeof(header) ||
        send_all(socket_fd, header, (size_t)length) < 0 || head_only) {
        return;
    }
    while (remaining > 0 && atomic_load(&server->running)) {
        size_t wanted = remaining < sizeof(buffer) ? (size_t)remaining
                                                    : sizeof(buffer);
        ssize_t count = pread(file_fd, buffer, wanted, (off_t)start);
        if (count <= 0 || send_all(socket_fd, buffer, (size_t)count) < 0) break;
        start += (uint64_t)count;
        remaining -= (uint64_t)count;
    }
}

static void handle_recording_file(http_control_server_t *server, int fd,
                                  const char *request, const char *method,
                                  const char *name, int download)
{
    app_stats_snapshot_t stats;
    uint64_t size = 0;
    int file_fd;
    int head_only = strcmp(method, "HEAD") == 0;

    if (strcmp(method, "GET") != 0 && !head_only) {
        send_json(fd, 405, "Method Not Allowed",
                  "{\"ok\":false,\"error\":\"method_not_allowed\"}\n");
        return;
    }
    if (!download && !has_suffix(name, ".mp4")) {
        send_json(fd, 415, "Unsupported Media Type",
                  "{\"ok\":false,\"error\":\"not_playable\"}\n");
        return;
    }
    app_stats_snapshot(server->stats, &stats);
    if (!recording_path_is_available(server, stats.recording_directory)) {
        send_json(fd, 503, "Service Unavailable",
                  "{\"ok\":false,\"error\":\"storage_unavailable\"}\n");
        return;
    }
    if (recording_catalog_open(stats.recording_directory, name, download,
                               &file_fd, &size) < 0) {
        send_json(fd, 404, "Not Found",
                  "{\"ok\":false,\"error\":\"recording_not_found\"}\n");
        return;
    }
    send_file(server, fd, file_fd, size, request, name, download, head_only);
    close(file_fd);
}

static void handle_recording_mutation(http_control_server_t *server, int fd,
                                      const char *method, const char *name,
                                      int recover)
{
    app_stats_snapshot_t stats;
    char recovered[RECORDING_CATALOG_NAME_MAX];
    char body[512];
    int result;

    if (strcmp(method, "POST") != 0) {
        send_json(fd, 405, "Method Not Allowed",
                  "{\"ok\":false,\"error\":\"method_not_allowed\"}\n");
        return;
    }
    app_stats_snapshot(server->stats, &stats);
    if (!recording_path_is_available(server, stats.recording_directory)) {
        send_json(fd, 503, "Service Unavailable",
                  "{\"ok\":false,\"error\":\"storage_unavailable\"}\n");
        return;
    }
    if (is_active_recording_part(&stats, name)) {
        send_json(fd, 409, "Conflict",
                  "{\"ok\":false,\"error\":\"recording_active\"}\n");
        return;
    }
    if (recover) {
        result = recording_catalog_recover(stats.recording_directory, name,
                                           recovered, sizeof(recovered));
        if (result == 0) {
            snprintf(body, sizeof(body),
                     "{\"ok\":true,\"recovered\":\"%.159s\"}\n",
                     recovered);
            send_json(fd, 200, "OK", body);
            return;
        }
        send_json(fd, 422, "Unprocessable Content",
                  "{\"ok\":false,\"error\":\"recovery_failed\"}\n");
        return;
    }
    result = recording_catalog_delete(stats.recording_directory, name);
    if (result < 0) {
        send_json(fd, 404, "Not Found",
                  "{\"ok\":false,\"error\":\"recording_not_found\"}\n");
        return;
    }
    snprintf(body, sizeof(body),
             "{\"ok\":true,\"deleted\":\"%.159s\"}\n", name);
    send_json(fd, 200, "OK", body);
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
    char recording_directory[APP_STATS_PATH_MAX * 2];
    char audio_device[256];
    char audio_last_error[256];
    http_storage_status_t storage;
    char escaped_sd_mount_point[APP_STATS_PATH_MAX * 2];
    char escaped_recording_location[APP_STATS_PATH_MAX * 2];
    int sd_mounted = 0;
    rtsp_h264_clients_snapshot_t clients;
    system_metrics_snapshot_t system;
    app_stats_snapshot(server->stats, &s);
    read_clients_snapshot(server, &clients);
    pthread_mutex_lock(&server->system_metrics_mutex);
    system_metrics_sample(&server->system_metrics, &system);
    pthread_mutex_unlock(&server->system_metrics_mutex);
    json_escape(s.recording_path, recording_path, sizeof(recording_path));
    json_escape(s.recording_directory, recording_directory,
                sizeof(recording_directory));
    json_escape(s.audio_device, audio_device, sizeof(audio_device));
    json_escape(s.audio_last_error, audio_last_error,
                sizeof(audio_last_error));
    memset(&storage, 0, sizeof(storage));
    if (server->storage_snapshot) {
        (void)server->storage_snapshot(server->control_opaque, &storage);
        sd_mounted = storage.mounted;
    }
    json_escape(storage.mount_point, escaped_sd_mount_point,
                sizeof(escaped_sd_mount_point));
    json_escape(storage.recording_location, escaped_recording_location,
                sizeof(escaped_recording_location));
    snprintf(body, sizeof(body),
             "{\n"
             "  \"uptime_seconds\": %.3f,\n"
             "  \"capture\": {\"frames\": %lu, \"bytes\": %lu},\n"
             "  \"queue\": {\"depth\": %d, \"dropped\": %lu},\n"
             "  \"encode\": {\"enabled\": %s, \"frames_in\": %lu, \"packets_out\": %lu, \"errors\": %lu},\n"
             "  \"rtsp\": {\"enabled\": %s, \"active_clients\": %d, \"playing_clients\": %d, \"max_clients\": %d},\n"
             "  \"rtp\": {\"packets_sent\": %lu, \"audio_packets_sent\": %lu, \"audio_bytes_sent\": %lu, \"audio_dropped\": %lu},\n"
             "  \"system\": {\"cpu_valid\": %s, \"cpu_usage_percent\": %.2f, \"memory_valid\": %s, \"memory_available_bytes\": %llu, \"memory_total_bytes\": %llu, \"network_valid\": %s, \"network_download_bytes_per_second\": %.2f, \"network_upload_bytes_per_second\": %.2f},\n"
             "  \"storage\": {\"sd_mounted\": %s, \"sd_mount_point\": \"%s\", \"recording_location\": \"%s\", \"safe_eject_available\": %s, \"total_bytes\": %llu, \"available_bytes\": %llu, \"used_percent\": %.2f, \"full_policy\": \"%s\", \"minimum_free_bytes\": %llu, \"space_warning\": %s, \"stopped_by_space\": %s},\n"
             "  \"audio\": {\"enabled\": %s, \"connected\": %s, \"capturing\": %s, \"device\": \"%s\", \"codec\": \"%s\", \"sample_rate\": %d, \"channels\": %d, \"bitrate\": %d, \"pcm_frames\": %lu, \"aac_packets\": %lu, \"aac_bytes\": %lu, \"xruns\": %lu, \"read_errors\": %lu, \"encode_errors\": %lu, \"last_error\": \"%s\"},\n"
             "  \"recording\": {\"active\": %s, \"waiting_for_idr\": %s, \"has_audio\": %s, \"video_codec\": \"h264\", \"audio_codec\": \"%s\", \"bytes\": %lu, \"packets\": %lu, \"dropped\": %lu, \"files\": %lu, \"write_errors\": %lu, \"segment_duration_seconds\": %d, \"format\": \"fragmented_mp4\", \"directory\": \"%s\", \"path\": \"%s\"},\n"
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
             s.audio_rtp_packets_sent, s.audio_rtp_bytes_sent,
             s.audio_rtp_dropped,
             system.cpu_valid ? "true" : "false", system.cpu_usage_percent,
             system.memory_valid ? "true" : "false",
             (unsigned long long)system.memory_available_bytes,
             (unsigned long long)system.memory_total_bytes,
             system.network_valid ? "true" : "false",
             system.network_download_bytes_per_second,
             system.network_upload_bytes_per_second,
             sd_mounted ? "true" : "false", escaped_sd_mount_point,
             escaped_recording_location,
             sd_mounted && !s.recording_active ? "true" : "false",
             (unsigned long long)storage.total_bytes,
             (unsigned long long)storage.available_bytes,
             storage.total_bytes ?
                 100.0 * (double)(storage.total_bytes - storage.available_bytes) /
                     (double)storage.total_bytes : 0.0,
             storage.full_policy == 1 ? "delete_oldest" : "stop",
             (unsigned long long)storage.minimum_free_bytes,
             sd_mounted && storage.available_bytes <= storage.minimum_free_bytes
                 ? "true" : "false",
             storage.stopped_by_space ? "true" : "false",
             s.audio_enabled ? "true" : "false",
             s.audio_connected ? "true" : "false",
             s.audio_capturing ? "true" : "false",
             audio_device, s.audio_enabled ? "aac" : "",
             s.audio_sample_rate, s.audio_channels, s.audio_bitrate,
             s.audio_pcm_frames, s.audio_aac_packets, s.audio_aac_bytes,
             s.audio_xruns, s.audio_read_errors, s.audio_encode_errors,
             audio_last_error,
             s.recording_active ? "true" : "false",
             s.recording_waiting_for_idr ? "true" : "false",
             s.audio_enabled ? "true" : "false",
             s.audio_enabled ? "aac" : "",
             s.recording_bytes,
             s.recording_packets, s.recording_dropped, s.recording_files,
             s.recording_write_errors,
             s.recording_segment_duration_seconds,
             recording_directory, recording_path,
             s.preview_enabled ? "true" : "false",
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
                           "\"state\":\"%s\",\"rtp_port\":%u,"
                           "\"audio_rtp_port\":%u,"
                           "\"rtp_packets_sent\":%lu,"
                           "\"audio_rtp_packets_sent\":%lu,"
                           "\"connected_at_unix\":%lld,"
                           "\"connected_seconds\":%.3f}",
                           i ? "," : "", client->ip,
                           (unsigned int)client->rtsp_port, client->session_id,
                           client->state, (unsigned int)client->video_rtp_port,
                           (unsigned int)client->audio_rtp_port,
                           client->video_rtp_packets_sent,
                           client->audio_rtp_packets_sent,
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

static int append_camera_control_json(char *body, size_t capacity,
                                      size_t *used,
                                      const camera_control_info_t *info,
                                      int prepend_comma)
{
    char escaped_key[CAMERA_CONTROL_KEY_MAX * 2];
    char escaped_name[CAMERA_CONTROL_NAME_MAX * 2];
    int failed;
    json_escape(info->key, escaped_key, sizeof(escaped_key));
    json_escape(info->name, escaped_name, sizeof(escaped_name));
    failed = append_format(
        body, capacity, used,
        "%s{\"key\":\"%s\",\"name\":\"%s\",\"cid\":%u,"
        "\"type\":%u,\"flags\":%u,\"supported\":%s,"
        "\"writable\":%s,\"current_valid\":%s,"
        "\"minimum\":%lld,\"maximum\":%lld,\"step\":%llu,"
        "\"default\":%lld,\"current\":%lld,\"menu\":[",
        prepend_comma ? "," : "", escaped_key, escaped_name,
        info->v4l2_id, info->type, info->flags,
        info->supported ? "true" : "false",
        info->writable ? "true" : "false",
        info->current_valid ? "true" : "false",
        (long long)info->minimum, (long long)info->maximum,
        (unsigned long long)info->step,
        (long long)info->default_value, (long long)info->current_value) < 0;
    for (size_t i = 0; !failed && i < info->menu_count; i++) {
        char escaped_menu[CAMERA_CONTROL_MENU_NAME_MAX * 2];
        json_escape(info->menu[i].name, escaped_menu, sizeof(escaped_menu));
        failed |= append_format(
            body, capacity, used,
            "%s{\"value\":%lld,\"name\":\"%s\"}",
            i ? "," : "", (long long)info->menu[i].value,
            escaped_menu) < 0;
    }
    failed |= append_format(body, capacity, used, "]}") < 0;
    return failed ? -1 : 0;
}

static int format_camera_controls_json(
    const camera_controls_snapshot_t *snapshot,
    char *body, size_t capacity, size_t *body_size)
{
    char escaped_device[CAMERA_CONTROLS_DEVICE_NAME_MAX * 2];
    size_t used = 0;
    int failed;
    json_escape(snapshot->device_name, escaped_device, sizeof(escaped_device));
    failed = append_format(body, capacity, &used,
                           "{\"available\":true,\"device\":\"%s\","
                           "\"controls\":[", escaped_device) < 0;
    for (size_t i = 0; !failed && i < snapshot->control_count; i++) {
        failed |= append_camera_control_json(body, capacity, &used,
                                             &snapshot->controls[i],
                                             i != 0) < 0;
    }
    failed |= append_format(body, capacity, &used, "]}\n") < 0;
    if (failed) return -1;
    *body_size = used;
    return 0;
}

static void handle_camera_controls(http_control_server_t *server, int fd)
{
    camera_controls_snapshot_t snapshot;
    char body[HTTP_BODY_MAX];
    size_t body_size;
    if (!server->camera_controls_snapshot) {
        send_json(fd, 200, "OK",
                  "{\"available\":false,\"controls\":[]}\n");
        return;
    }
    if (server->camera_controls_snapshot(server->camera_control_opaque,
                                         &snapshot) < 0) {
        send_json(fd, 503, "Service Unavailable",
                  "{\"ok\":false,\"error\":\"camera_control_io\"}\n");
        return;
    }
    if (format_camera_controls_json(&snapshot, body, sizeof(body),
                                    &body_size) < 0) {
        send_json(fd, 500, "Internal Server Error",
                  "{\"ok\":false,\"error\":\"response_too_large\"}\n");
        return;
    }
    send_response_data(fd, 200, "OK", "application/json; charset=utf-8",
                       body, body_size);
}

static int parse_camera_control_update(const char *command,
                                       camera_control_update_t *update)
{
    char copy[192];
    char *save = NULL;
    char *group;
    char *mode;
    char *value;
    char *second_value;
    char *extra;
    char *end = NULL;
    long long parsed;
    long long parsed_second;
    if (!command || !command[0] || !update ||
        strlen(command) >= sizeof(copy)) return -1;
    snprintf(copy, sizeof(copy), "%s", command);
    group = strtok_r(copy, "/", &save);
    mode = strtok_r(NULL, "/", &save);
    value = strtok_r(NULL, "/", &save);
    second_value = strtok_r(NULL, "/", &save);
    extra = strtok_r(NULL, "/", &save);
    if (!group || !mode || extra) return -1;
    memset(update, 0, sizeof(*update));
    if (strcmp(group, "exposure") == 0) {
        update->group = CAMERA_CONTROL_GROUP_EXPOSURE;
    } else if (strcmp(group, "gain") == 0) {
        update->group = CAMERA_CONTROL_GROUP_GAIN;
    } else if (strcmp(group, "white_balance") == 0) {
        update->group = CAMERA_CONTROL_GROUP_WHITE_BALANCE;
    } else {
        return -1;
    }
    if (strcmp(mode, "auto") == 0) {
        if (value || second_value) return -1;
        update->mode = CAMERA_CONTROL_MODE_AUTO;
        return 0;
    }
    if (strcmp(mode, "manual") != 0) return -1;
    update->mode = CAMERA_CONTROL_MODE_MANUAL;
    if (!value) return 0;
    errno = 0;
    parsed = strtoll(value, &end, 10);
    if (errno || !end || *end != '\0') return -1;
    if (second_value) {
        if (update->group != CAMERA_CONTROL_GROUP_WHITE_BALANCE) return -1;
        errno = 0;
        end = NULL;
        parsed_second = strtoll(second_value, &end, 10);
        if (errno || !end || *end != '\0') return -1;
        update->has_red_blue = 1;
        update->red_balance = (int64_t)parsed;
        update->blue_balance = (int64_t)parsed_second;
    } else {
        update->has_value = 1;
        update->value = (int64_t)parsed;
    }
    return 0;
}

static void handle_camera_control_update(http_control_server_t *server, int fd,
                                         const char *command)
{
    camera_control_update_t update;
    int result;
    if (!server->camera_control_update) {
        send_json(fd, 503, "Service Unavailable",
                  "{\"ok\":false,\"error\":\"camera_control_unavailable\"}\n");
        return;
    }
    if (parse_camera_control_update(command, &update) < 0) {
        send_json(fd, 400, "Bad Request",
                  "{\"ok\":false,\"error\":\"invalid_camera_control\"}\n");
        return;
    }
    result = server->camera_control_update(server->camera_control_opaque,
                                           &update);
    if (result == CAMERA_CONTROL_ERROR_INVALID ||
        result == CAMERA_CONTROL_ERROR_OUT_OF_RANGE) {
        send_json(fd, 400, "Bad Request",
                  result == CAMERA_CONTROL_ERROR_OUT_OF_RANGE
                      ? "{\"ok\":false,\"error\":\"out_of_range\"}\n"
                      : "{\"ok\":false,\"error\":\"invalid_camera_control\"}\n");
        return;
    }
    if (result == CAMERA_CONTROL_ERROR_UNSUPPORTED) {
        send_json(fd, 422, "Unprocessable Content",
                  "{\"ok\":false,\"error\":\"control_unsupported\"}\n");
        return;
    }
    if (result == CAMERA_CONTROL_ERROR_READ_ONLY ||
        result == CAMERA_CONTROL_ERROR_INACTIVE) {
        send_json(fd, 409, "Conflict",
                  result == CAMERA_CONTROL_ERROR_READ_ONLY
                      ? "{\"ok\":false,\"error\":\"control_read_only\"}\n"
                      : "{\"ok\":false,\"error\":\"control_inactive_or_busy\"}\n");
        return;
    }
    if (result < 0) {
        send_json(fd, 503, "Service Unavailable",
                  "{\"ok\":false,\"error\":\"camera_control_io\"}\n");
        return;
    }
    send_json(fd, 200, "OK", "{\"ok\":true}\n");
}

/*
 * 处理单个短连接请求。
 * 当前只解析请求行中的 method/path，不处理请求体和持久连接，适合设备侧小型
 * 控制面；支持控制台首页、状态/客户端/录像目录查询、MP4 Range 传输、快照和
 * 控制命令，以及基础 400、404、405 响应。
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

    if (strcmp(path, "/camera/controls") == 0) {
        if (strcmp(method, "GET") != 0) {
            send_json(fd, 405, "Method Not Allowed",
                      "{\"ok\":false,\"error\":\"method_not_allowed\"}\n");
        } else {
            handle_camera_controls(server, fd);
        }
        return;
    }

    if (strncmp(path, HTTP_CAMERA_CONTROL_PREFIX,
                strlen(HTTP_CAMERA_CONTROL_PREFIX)) == 0) {
        if (strcmp(method, "POST") != 0) {
            send_json(fd, 405, "Method Not Allowed",
                      "{\"ok\":false,\"error\":\"method_not_allowed\"}\n");
        } else {
            handle_camera_control_update(
                server, fd, path + strlen(HTTP_CAMERA_CONTROL_PREFIX));
        }
        return;
    }

    if (strcmp(path, "/recordings") == 0) {
        if (strcmp(method, "GET") != 0) {
            send_json(fd, 405, "Method Not Allowed",
                      "{\"ok\":false,\"error\":\"method_not_allowed\"}\n");
        } else {
            handle_recordings(server, fd);
        }
        return;
    }

    if (strncmp(path, HTTP_RECORDING_FILE_PREFIX,
                strlen(HTTP_RECORDING_FILE_PREFIX)) == 0) {
        handle_recording_file(server, fd, request, method,
                              path + strlen(HTTP_RECORDING_FILE_PREFIX), 0);
        return;
    }

    if (strncmp(path, HTTP_RECORDING_DOWNLOAD_PREFIX,
                strlen(HTTP_RECORDING_DOWNLOAD_PREFIX)) == 0) {
        handle_recording_file(server, fd, request, method,
                              path + strlen(HTTP_RECORDING_DOWNLOAD_PREFIX), 1);
        return;
    }

    if (strncmp(path, HTTP_RECORDING_DELETE_PREFIX,
                strlen(HTTP_RECORDING_DELETE_PREFIX)) == 0) {
        handle_recording_mutation(
            server, fd, method,
            path + strlen(HTTP_RECORDING_DELETE_PREFIX), 0);
        return;
    }

    if (strncmp(path, HTTP_RECORDING_RECOVER_PREFIX,
                strlen(HTTP_RECORDING_RECOVER_PREFIX)) == 0) {
        handle_recording_mutation(
            server, fd, method,
            path + strlen(HTTP_RECORDING_RECOVER_PREFIX), 1);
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
        LOG_INFO("http_control: request_idr accepted, control_idr_requests=%lu\n", count);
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
        char escaped_directory[APP_STATS_PATH_MAX * 2];
        char body[2200];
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
        json_escape(s.recording_directory, escaped_directory,
                    sizeof(escaped_directory));
        snprintf(body, sizeof(body),
                 "{\"ok\":true,\"recording\":%s,\"directory\":\"%s\",\"path\":\"%s\"}\n",
                 s.recording_active ? "true" : "false",
                 escaped_directory, escaped_path);
        send_json(fd, 200, "OK", body);
        return;
    }

    if (strncmp(path, HTTP_RECORD_DIRECTORY_PREFIX,
                strlen(HTTP_RECORD_DIRECTORY_PREFIX)) == 0) {
        const char *target_id = path + strlen(HTTP_RECORD_DIRECTORY_PREFIX);
        app_stats_snapshot_t s;
        char escaped_directory[APP_STATS_PATH_MAX * 2];
        char body[1600];
        int result;

        if (strcmp(method, "POST") != 0) {
            send_json(fd, 405, "Method Not Allowed", "{\"ok\":false,\"error\":\"method_not_allowed\"}\n");
            return;
        }
        if (!valid_session_id(target_id)) {
            send_json(fd, 400, "Bad Request", "{\"ok\":false,\"error\":\"invalid_storage_target\"}\n");
            return;
        }
        if (!server->set_record_directory) {
            send_json(fd, 503, "Service Unavailable", "{\"ok\":false,\"error\":\"recording_unavailable\"}\n");
            return;
        }
        result = server->set_record_directory(server->control_opaque, target_id);
        if (result == HTTP_RECORD_DIRECTORY_BUSY) {
            send_json(fd, 409, "Conflict", "{\"ok\":false,\"error\":\"recording_active\"}\n");
            return;
        }
        if (result == HTTP_RECORD_DIRECTORY_UNKNOWN) {
            send_json(fd, 400, "Bad Request", "{\"ok\":false,\"error\":\"unknown_storage_target\"}\n");
            return;
        }
        if (result == HTTP_RECORD_DIRECTORY_UNAVAILABLE || result < 0) {
            send_json(fd, 503, "Service Unavailable", "{\"ok\":false,\"error\":\"storage_unavailable\"}\n");
            return;
        }
        app_stats_snapshot(server->stats, &s);
        json_escape(s.recording_directory, escaped_directory,
                    sizeof(escaped_directory));
        snprintf(body, sizeof(body),
                 "{\"ok\":true,\"target\":\"%.31s\",\"directory\":\"%s\"}\n",
                 target_id, escaped_directory);
        send_json(fd, 200, "OK", body);
        return;
    }

    if (strcmp(path, "/control/storage/eject") == 0) {
        int result;
        if (strcmp(method, "POST") != 0) {
            send_json(fd, 405, "Method Not Allowed",
                      "{\"ok\":false,\"error\":\"method_not_allowed\"}\n");
            return;
        }
        if (!server->eject_storage) {
            send_json(fd, 503, "Service Unavailable",
                      "{\"ok\":false,\"error\":\"storage_control_unavailable\"}\n");
            return;
        }
        result = server->eject_storage(server->control_opaque);
        if (result == HTTP_STORAGE_BUSY) {
            send_json(fd, 409, "Conflict",
                      "{\"ok\":false,\"error\":\"recording_active\"}\n");
            return;
        }
        if (result < 0) {
            send_json(fd, 503, "Service Unavailable",
                      "{\"ok\":false,\"error\":\"storage_eject_failed\"}\n");
            return;
        }
        send_json(fd, 200, "OK",
                  "{\"ok\":true,\"ejected\":true}\n");
        return;
    }

    if (strncmp(path, HTTP_STORAGE_POLICY_PREFIX,
                strlen(HTTP_STORAGE_POLICY_PREFIX)) == 0) {
        const char *value = path + strlen(HTTP_STORAGE_POLICY_PREFIX);
        const char *slash = strchr(value, '/');
        char policy_name[24];
        char *end = NULL;
        unsigned long long threshold_mib;
        int policy;
        if (strcmp(method, "POST") != 0) {
            send_json(fd, 405, "Method Not Allowed",
                      "{\"ok\":false,\"error\":\"method_not_allowed\"}\n");
            return;
        }
        if (!slash || (size_t)(slash - value) >= sizeof(policy_name)) {
            send_json(fd, 400, "Bad Request",
                      "{\"ok\":false,\"error\":\"invalid_storage_policy\"}\n");
            return;
        }
        memcpy(policy_name, value, (size_t)(slash - value));
        policy_name[slash - value] = '\0';
        policy = strcmp(policy_name, "delete_oldest") == 0 ? 1 :
                 strcmp(policy_name, "stop") == 0 ? 0 : -1;
        errno = 0;
        threshold_mib = strtoull(slash + 1, &end, 10);
        if (policy < 0 || errno || !end || *end != '\0' ||
            threshold_mib > 1048576ULL) {
            send_json(fd, 400, "Bad Request",
                      "{\"ok\":false,\"error\":\"invalid_storage_policy\"}\n");
            return;
        }
        if (!server->set_storage_policy ||
            server->set_storage_policy(server->control_opaque, policy,
                (uint64_t)threshold_mib * 1024ULL * 1024ULL) < 0) {
            send_json(fd, 503, "Service Unavailable",
                      "{\"ok\":false,\"error\":\"storage_control_unavailable\"}\n");
            return;
        }
        send_json(fd, 200, "OK", "{\"ok\":true}\n");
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
        LOG_INFO("http_control: disconnected RTSP client session=%s\n", session_id);
        snprintf(body, sizeof(body),
                 "{\"ok\":true,\"disconnected\":true,\"session\":\"%.31s\"}\n",
                 session_id);
        send_json(fd, 200, "OK", body);
        return;
    }

    send_json(fd, 404, "Not Found", "{\"ok\":false,\"error\":\"not_found\"}\n");
}

typedef struct http_client_task {
    http_control_server_t *server;
    int fd;
} http_client_task_t;

static void worker_finished(http_control_server_t *server)
{
    pthread_mutex_lock(&server->workers_mutex);
    server->active_workers--;
    if (server->active_workers == 0) {
        pthread_cond_broadcast(&server->workers_drained);
    }
    pthread_mutex_unlock(&server->workers_mutex);
}

static void *client_worker(void *opaque)
{
    http_client_task_t *task = opaque;
    http_control_server_t *server = task->server;
    int fd = task->fd;
    free(task);
    handle_client(server, fd);
    close(fd);
    worker_finished(server);
    return NULL;
}

/*
 * 后台服务线程只负责 accept；每个连接交给独立短生命周期线程，避免大 MP4 下载
 * 阻塞 /status 和控制请求。客户端 socket 设置超时，退出时会等待工作线程收尾。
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
        {
            http_client_task_t *task = malloc(sizeof(*task));
            pthread_t worker;
            if (!task) {
                handle_client(server, fd);
                close(fd);
                continue;
            }
            task->server = server;
            task->fd = fd;
            pthread_mutex_lock(&server->workers_mutex);
            if (server->active_workers >= HTTP_MAX_WORKERS) {
                pthread_mutex_unlock(&server->workers_mutex);
                free(task);
                send_json(fd, 503, "Service Unavailable",
                          "{\"ok\":false,\"error\":\"server_busy\"}\n");
                close(fd);
                continue;
            }
            server->active_workers++;
            pthread_mutex_unlock(&server->workers_mutex);
            if (pthread_create(&worker, NULL, client_worker, task) != 0) {
                worker_finished(server);
                free(task);
                handle_client(server, fd);
                close(fd);
            } else {
                pthread_detach(worker);
            }
        }
    }
    return NULL;
}

static void destroy_server_sync(http_control_server_t *server)
{
    if (server->system_metrics_mutex_initialized) {
        pthread_mutex_destroy(&server->system_metrics_mutex);
        server->system_metrics_mutex_initialized = 0;
    }
    if (server->workers_sync_initialized) {
        pthread_cond_destroy(&server->workers_drained);
        pthread_mutex_destroy(&server->workers_mutex);
        server->workers_sync_initialized = 0;
    }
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
    if (pthread_mutex_init(&server->workers_mutex, NULL) != 0) return -1;
    if (pthread_cond_init(&server->workers_drained, NULL) != 0) {
        pthread_mutex_destroy(&server->workers_mutex);
        return -1;
    }
    server->workers_sync_initialized = 1;
    if (pthread_mutex_init(&server->system_metrics_mutex, NULL) != 0) {
        destroy_server_sync(server);
        return -1;
    }
    server->system_metrics_mutex_initialized = 1;
    server->listen_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (server->listen_fd < 0) {
        destroy_server_sync(server);
        return -1;
    }
    setsockopt(server->listen_fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons((uint16_t)cfg->port);
    if (bind(server->listen_fd, (struct sockaddr *)&addr, sizeof(addr)) < 0 ||
        listen(server->listen_fd, 8) < 0) {
        close(server->listen_fd);
        server->listen_fd = -1;
        destroy_server_sync(server);
        return -1;
    }
    server->port = cfg->port;
    server->stats = cfg->stats;
    server->request_idr = cfg->request_idr;
    server->start_recording = cfg->start_recording;
    server->stop_recording = cfg->stop_recording;
    server->set_record_directory = cfg->set_record_directory;
    server->validate_record_path = cfg->validate_record_path;
    server->record_path_validator_opaque = cfg->record_path_validator_opaque;
    server->storage_snapshot = cfg->storage_snapshot;
    server->set_storage_policy = cfg->set_storage_policy;
    server->eject_storage = cfg->eject_storage;
    server->restart_stream = cfg->restart_stream;
    server->control_opaque = cfg->control_opaque;
    server->camera_controls_snapshot = cfg->camera_controls_snapshot;
    server->camera_control_update = cfg->camera_control_update;
    server->camera_control_opaque = cfg->camera_control_opaque;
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
        destroy_server_sync(server);
        return -1;
    }
    LOG_INFO("http_control: listening on 0.0.0.0:%d\n", server->port);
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
    pthread_mutex_lock(&server->workers_mutex);
    while (server->active_workers > 0) {
        pthread_cond_wait(&server->workers_drained, &server->workers_mutex);
    }
    pthread_mutex_unlock(&server->workers_mutex);
    destroy_server_sync(server);
    LOG_INFO("http_control: stopped\n");
}
