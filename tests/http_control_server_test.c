#include "app_stats.h"
#include "http_control_server.h"

#include <arpa/inet.h>
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static int idr_requests;
static int start_requests;
static int stop_requests;
static int restart_requests;
static int disconnect_requests;
static int directory_requests;
static int eject_requests;
static int policy_requests;
static int camera_update_requests;
static int recording_path_available = 1;
static camera_control_update_t last_camera_update;
static char disconnected_session[32];
static app_stats_t *test_stats;
static const char *test_record_directory = "/tmp";

static int validate_record_path(const char *directory, void *opaque)
{
    (void)directory;
    (void)opaque;
    return recording_path_available ? 0 : -1;
}

static void create_file(const char *path, const char *data)
{
    FILE *file = fopen(path, "wb");
    assert(file != NULL);
    assert(fwrite(data, 1, strlen(data), file) == strlen(data));
    assert(fclose(file) == 0);
}

static int clients_snapshot(void *opaque,
                            rtsp_h264_clients_snapshot_t *snapshot)
{
    (void)opaque;
    memset(snapshot, 0, sizeof(*snapshot));
    snapshot->active_clients = 2;
    snapshot->playing_clients = 1;
    snapshot->capacity = RTSP_H264_MAX_CLIENTS;
    snapshot->client_count = 2;

    snprintf(snapshot->clients[0].ip, sizeof(snapshot->clients[0].ip),
             "192.168.1.20");
    snapshot->clients[0].rtsp_port = 50432;
    snapshot->clients[0].rtp_port = 12000;
    snprintf(snapshot->clients[0].session_id,
             sizeof(snapshot->clients[0].session_id), "00000001");
    snprintf(snapshot->clients[0].state,
             sizeof(snapshot->clients[0].state), "playing");
    snapshot->clients[0].connected_seconds = 12.5;
    snapshot->clients[0].connected_at_unix = 1700000000;
    snapshot->clients[0].rtp_packets_sent = 345;

    snprintf(snapshot->clients[1].ip, sizeof(snapshot->clients[1].ip),
             "192.168.1.21");
    snapshot->clients[1].rtsp_port = 50433;
    snprintf(snapshot->clients[1].session_id,
             sizeof(snapshot->clients[1].session_id), "00000002");
    snprintf(snapshot->clients[1].state,
             sizeof(snapshot->clients[1].state), "connected");
    snapshot->clients[1].connected_seconds = 3.0;
    return 0;
}

static int request_idr(void *opaque)
{
    (void)opaque;
    idr_requests++;
    return 0;
}

static int start_recording(void *opaque)
{
    (void)opaque;
    start_requests++;
    app_stats_update_recording(test_stats, 1, 0, 0, 0, 0, 0, 1, 600,
                               test_record_directory, "/tmp/test.mp4");
    return 0;
}

static int stop_recording(void *opaque)
{
    (void)opaque;
    stop_requests++;
    app_stats_update_recording(test_stats, 0, 1234, 2, 0, 1, 0, 0, 600,
                               test_record_directory, "/tmp/test.mp4");
    return 0;
}

static int restart_stream(void *opaque)
{
    (void)opaque;
    restart_requests++;
    return 0;
}

static int disconnect_rtsp_client(void *opaque, const char *session_id)
{
    (void)opaque;
    disconnect_requests++;
    snprintf(disconnected_session, sizeof(disconnected_session), "%s", session_id);
    return strcmp(session_id, "00000001") == 0
               ? 0
               : RTSP_H264_CLIENT_NOT_FOUND;
}

static int set_record_directory(void *opaque, const char *target_id)
{
    app_stats_snapshot_t snapshot;
    (void)opaque;
    directory_requests++;
    if (strcmp(target_id, "busy") == 0) return HTTP_RECORD_DIRECTORY_BUSY;
    if (strcmp(target_id, "missing") == 0) return HTTP_RECORD_DIRECTORY_UNAVAILABLE;
    if (strcmp(target_id, "local") != 0) return HTTP_RECORD_DIRECTORY_UNKNOWN;

    test_record_directory = "./recordings";
    app_stats_snapshot(test_stats, &snapshot);
    app_stats_update_recording(test_stats, snapshot.recording_active,
                               snapshot.recording_bytes, snapshot.recording_packets,
                               snapshot.recording_dropped, snapshot.recording_files,
                               snapshot.recording_write_errors,
                               snapshot.recording_waiting_for_idr,
                               snapshot.recording_segment_duration_seconds,
                               test_record_directory, snapshot.recording_path);
    return 0;
}

static int storage_snapshot(void *opaque, http_storage_status_t *status)
{
    (void)opaque;
    memset(status, 0, sizeof(*status));
    status->mounted = 1;
    status->total_bytes = 1024 * 1024;
    status->available_bytes = 512 * 1024;
    snprintf(status->mount_point, sizeof(status->mount_point),
             "/media/test-sd");
    return 1;
}

static int set_storage_policy(void *opaque, int policy,
                              uint64_t minimum_free_bytes)
{
    (void)opaque;
    assert(policy == 1);
    assert(minimum_free_bytes == 256ULL * 1024ULL * 1024ULL);
    policy_requests++;
    return 0;
}

static int eject_storage(void *opaque)
{
    app_stats_snapshot_t snapshot;
    (void)opaque;
    app_stats_snapshot(test_stats, &snapshot);
    if (snapshot.recording_active) return HTTP_STORAGE_BUSY;
    eject_requests++;
    return 0;
}

static int camera_controls_snapshot_callback(
    void *opaque, camera_controls_snapshot_t *snapshot)
{
    camera_control_info_t *mode;
    camera_control_info_t *value;
    (void)opaque;
    memset(snapshot, 0, sizeof(*snapshot));
    snprintf(snapshot->device_name, sizeof(snapshot->device_name),
             "/dev/v4l-subdev2");
    snapshot->control_count = 2;
    mode = &snapshot->controls[0];
    mode->id = CAMERA_CONTROL_EXPOSURE_AUTO;
    mode->v4l2_id = V4L2_CID_EXPOSURE_AUTO;
    mode->type = V4L2_CTRL_TYPE_MENU;
    mode->supported = 1;
    mode->writable = 1;
    mode->current_valid = 1;
    mode->minimum = V4L2_EXPOSURE_AUTO;
    mode->maximum = V4L2_EXPOSURE_MANUAL;
    mode->step = 1;
    mode->current_value = V4L2_EXPOSURE_AUTO;
    snprintf(mode->key, sizeof(mode->key), "exposure_auto");
    snprintf(mode->name, sizeof(mode->name), "Exposure Mode");
    value = &snapshot->controls[1];
    value->id = CAMERA_CONTROL_EXPOSURE;
    value->v4l2_id = V4L2_CID_EXPOSURE_ABSOLUTE;
    value->type = V4L2_CTRL_TYPE_INTEGER;
    value->supported = 1;
    value->current_valid = 1;
    value->minimum = 10;
    value->maximum = 1000;
    value->step = 10;
    value->default_value = 100;
    value->current_value = 200;
    snprintf(value->key, sizeof(value->key), "exposure");
    snprintf(value->name, sizeof(value->name), "Exposure");
    return 0;
}

static int camera_control_update(void *opaque,
                                 const camera_control_update_t *update)
{
    (void)opaque;
    camera_update_requests++;
    last_camera_update = *update;
    if (update->group == CAMERA_CONTROL_GROUP_WHITE_BALANCE &&
        !update->has_red_blue) {
        return CAMERA_CONTROL_ERROR_UNSUPPORTED;
    }
    if (update->has_value && update->value == 999) {
        return CAMERA_CONTROL_ERROR_OUT_OF_RANGE;
    }
    return 0;
}

static void request(int port, const char *request_text, const char *expected)
{
    struct sockaddr_in addr = {0};
    char response[16384];
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    ssize_t length;
    size_t used = 0;
    assert(fd >= 0);
    addr.sin_family = AF_INET;
    addr.sin_port = htons((uint16_t)port);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    assert(connect(fd, (struct sockaddr *)&addr, sizeof(addr)) == 0);
    assert(send(fd, request_text, strlen(request_text), 0) > 0);
    while ((length = recv(fd, response + used, sizeof(response) - 1 - used, 0)) > 0) {
        used += (size_t)length;
        if (used == sizeof(response) - 1) break;
    }
    assert(used > 0);
    response[used] = '\0';
    assert(strstr(response, expected) != NULL);
    close(fd);
}

int main(void)
{
    char recordings_directory[] = "/tmp/http_recordings_test_XXXXXX";
    char mp4_path[512];
    char part_path[512];
    app_stats_t stats;
    http_control_server_t server;
    http_control_server_config_t cfg = {
        .port = 18080,
        .stats = &stats,
        .request_idr = request_idr,
        .start_recording = start_recording,
        .stop_recording = stop_recording,
        .set_record_directory = set_record_directory,
        .validate_record_path = validate_record_path,
        .record_path_validator_opaque = NULL,
        .storage_snapshot = storage_snapshot,
        .set_storage_policy = set_storage_policy,
        .eject_storage = eject_storage,
        .restart_stream = restart_stream,
        .control_opaque = NULL,
        .camera_controls_snapshot = camera_controls_snapshot_callback,
        .camera_control_update = camera_control_update,
        .camera_control_opaque = NULL,
        .clients_snapshot = clients_snapshot,
        .disconnect_rtsp_client = disconnect_rtsp_client,
    };
    assert(mkdtemp(recordings_directory) != NULL);
    snprintf(mp4_path, sizeof(mp4_path), "%s/record_unit.mp4",
             recordings_directory);
    snprintf(part_path, sizeof(part_path), "%s/record_legacy.h264.part",
             recordings_directory);
    create_file(mp4_path, "0123456789");
    create_file(part_path, "legacy");

    assert(app_stats_init(&stats) == 0);
    test_stats = &stats;
    app_stats_set_outputs(&stats, 1, 1);
    app_stats_update_pipeline(&stats, 12, 3456, 2, 1, 10, 9, 0, 20);
    app_stats_update_audio(&stats, 1, 1, 1, 48000, 1, 64000,
                           48000, 47, 6144, 0, 0, 0,
                           "hw:CARD=Device,DEV=0", "");
    assert(http_control_server_start(&server, &cfg) == 0);
    request(18080, "GET / HTTP/1.1\r\nHost: localhost\r\n\r\n", "RK3566 视频控制台");
    request(18080, "GET /status HTTP/1.1\r\nHost: localhost\r\n\r\n", "\"capture\": {\"frames\": 12");
    request(18080, "GET /camera/controls HTTP/1.1\r\nHost: localhost\r\n\r\n", "\"device\":\"/dev/v4l-subdev2\"");
    request(18080, "GET /camera/controls HTTP/1.1\r\nHost: localhost\r\n\r\n", "\"key\":\"exposure\"");
    request(18080, "POST /control/camera/exposure/manual/200 HTTP/1.1\r\nHost: localhost\r\nContent-Length: 0\r\n\r\n", "\"ok\":true");
    assert(last_camera_update.group == CAMERA_CONTROL_GROUP_EXPOSURE);
    assert(last_camera_update.mode == CAMERA_CONTROL_MODE_MANUAL);
    assert(last_camera_update.has_value && last_camera_update.value == 200);
    request(18080, "POST /control/camera/gain/auto HTTP/1.1\r\nHost: localhost\r\nContent-Length: 0\r\n\r\n", "\"ok\":true");
    assert(last_camera_update.group == CAMERA_CONTROL_GROUP_GAIN);
    assert(last_camera_update.mode == CAMERA_CONTROL_MODE_AUTO);
    assert(!last_camera_update.has_value);
    request(18080, "POST /control/camera/exposure/manual/999 HTTP/1.1\r\nHost: localhost\r\nContent-Length: 0\r\n\r\n", "400 Bad Request");
    request(18080, "POST /control/camera/white_balance/manual/120/140 HTTP/1.1\r\nHost: localhost\r\nContent-Length: 0\r\n\r\n", "\"ok\":true");
    assert(last_camera_update.group == CAMERA_CONTROL_GROUP_WHITE_BALANCE);
    assert(last_camera_update.has_red_blue);
    assert(last_camera_update.red_balance == 120);
    assert(last_camera_update.blue_balance == 140);
    request(18080, "POST /control/camera/white_balance/auto HTTP/1.1\r\nHost: localhost\r\nContent-Length: 0\r\n\r\n", "422 Unprocessable Content");
    request(18080, "POST /control/camera/exposure/bad HTTP/1.1\r\nHost: localhost\r\nContent-Length: 0\r\n\r\n", "400 Bad Request");
    request(18080, "GET /control/camera/exposure/auto HTTP/1.1\r\nHost: localhost\r\n\r\n", "405 Method Not Allowed");
    request(18080, "GET /status HTTP/1.1\r\nHost: localhost\r\n\r\n", "\"active_clients\": 2");
    request(18080, "GET /status HTTP/1.1\r\nHost: localhost\r\n\r\n", "\"playing_clients\": 1");
    request(18080, "GET /status HTTP/1.1\r\nHost: localhost\r\n\r\n", "\"system\": {\"cpu_valid\":");
    request(18080, "GET /status HTTP/1.1\r\nHost: localhost\r\n\r\n", "\"memory_valid\": true");
    request(18080, "GET /status HTTP/1.1\r\nHost: localhost\r\n\r\n", "\"network_download_bytes_per_second\":");
    request(18080, "GET /status HTTP/1.1\r\nHost: localhost\r\n\r\n", "\"network_upload_bytes_per_second\":");
    request(18080, "GET /status HTTP/1.1\r\nHost: localhost\r\n\r\n", "\"format\": \"fragmented_mp4\"");
    request(18080, "GET /status HTTP/1.1\r\nHost: localhost\r\n\r\n", "\"audio\": {\"enabled\": true");
    request(18080, "GET /status HTTP/1.1\r\nHost: localhost\r\n\r\n", "\"sample_rate\": 48000");
    request(18080, "GET /status HTTP/1.1\r\nHost: localhost\r\n\r\n", "\"has_audio\": true");
    request(18080, "GET /status HTTP/1.1\r\nHost: localhost\r\n\r\n", "\"storage\": {\"sd_mounted\": true");
    request(18080, "GET /status HTTP/1.1\r\nHost: localhost\r\n\r\n", "\"sd_mount_point\": \"/media/test-sd\"");
    request(18080, "GET /status HTTP/1.1\r\nHost: localhost\r\n\r\n", "\"total_bytes\": 1048576");
    request(18080, "POST /control/storage/policy/delete_oldest/256 HTTP/1.1\r\nHost: localhost\r\nContent-Length: 0\r\n\r\n", "\"ok\":true");
    request(18080, "GET /status HTTP/1.1\r\nHost: localhost\r\n\r\n", "\"segment_duration_seconds\": 0");
    request(18080, "POST /control/record/directory/local HTTP/1.1\r\nHost: localhost\r\nContent-Length: 0\r\n\r\n", "\"directory\":\"./recordings\"");
    request(18080, "GET /status HTTP/1.1\r\nHost: localhost\r\n\r\n", "\"directory\": \"./recordings\"");
    request(18080, "POST /control/record/directory/busy HTTP/1.1\r\nHost: localhost\r\nContent-Length: 0\r\n\r\n", "409 Conflict");
    request(18080, "POST /control/record/directory/unknown HTTP/1.1\r\nHost: localhost\r\nContent-Length: 0\r\n\r\n", "400 Bad Request");
    request(18080, "POST /control/record/directory/missing HTTP/1.1\r\nHost: localhost\r\nContent-Length: 0\r\n\r\n", "503 Service Unavailable");
    request(18080, "GET /control/record/directory/local HTTP/1.1\r\nHost: localhost\r\n\r\n", "405 Method Not Allowed");
    test_record_directory = recordings_directory;
    app_stats_update_recording(&stats, 0, 0, 0, 0, 0, 0, 0, 600,
                               recordings_directory, "");
    request(18080, "GET /recordings HTTP/1.1\r\nHost: localhost\r\n\r\n", "\"name\":\"record_unit.mp4\"");
    request(18080, "GET /recordings HTTP/1.1\r\nHost: localhost\r\n\r\n", "\"name\":\"record_legacy.h264.part\"");
    request(18080, "GET /recordings/file/record_unit.mp4 HTTP/1.1\r\nHost: localhost\r\n\r\n", "\r\n\r\n0123456789");
    request(18080, "GET /recordings/file/record_unit.mp4 HTTP/1.1\r\nHost: localhost\r\nRange: bytes=2-5\r\n\r\n", "206 Partial Content");
    request(18080, "GET /recordings/file/record_unit.mp4 HTTP/1.1\r\nHost: localhost\r\nRange: bytes=2-5\r\n\r\n", "\r\n\r\n2345");
    request(18080, "GET /recordings/download/record_legacy.h264.part HTTP/1.1\r\nHost: localhost\r\n\r\n", "Content-Disposition: attachment");
    recording_path_available = 0;
    request(18080, "GET /recordings HTTP/1.1\r\nHost: localhost\r\n\r\n",
            "503 Service Unavailable");
    request(18080, "POST /control/recordings/delete/record_unit.mp4 HTTP/1.1\r\nHost: localhost\r\nContent-Length: 0\r\n\r\n",
            "503 Service Unavailable");
    recording_path_available = 1;
    app_stats_update_recording(&stats, 1, 0, 0, 0, 0, 0, 0, 600,
                               recordings_directory, mp4_path);
    request(18080, "POST /control/recordings/delete/record_unit.mp4.part HTTP/1.1\r\nHost: localhost\r\nContent-Length: 0\r\n\r\n", "409 Conflict");
    app_stats_update_recording(&stats, 0, 0, 0, 0, 0, 0, 0, 600,
                               recordings_directory, "");
    request(18080, "POST /control/recordings/recover/record_legacy.h264.part HTTP/1.1\r\nHost: localhost\r\nContent-Length: 0\r\n\r\n", "422 Unprocessable Content");
    request(18080, "POST /control/recordings/delete/record_legacy.h264.part HTTP/1.1\r\nHost: localhost\r\nContent-Length: 0\r\n\r\n", "\"deleted\":\"record_legacy.h264.part\"");
    request(18080, "POST /control/recordings/delete/record_unit.mp4 HTTP/1.1\r\nHost: localhost\r\nContent-Length: 0\r\n\r\n", "\"deleted\":\"record_unit.mp4\"");
    request(18080, "GET /recordings/file/record_unit.mp4 HTTP/1.1\r\nHost: localhost\r\n\r\n", "404 Not Found");
    request(18080, "GET /clients HTTP/1.1\r\nHost: localhost\r\n\r\n", "\"active\":2,\"playing\":1,\"capacity\":8");
    request(18080, "GET /clients HTTP/1.1\r\nHost: localhost\r\n\r\n", "\"ip\":\"192.168.1.20\"");
    request(18080, "GET /clients HTTP/1.1\r\nHost: localhost\r\n\r\n", "\"session\":\"00000001\"");
    request(18080, "GET /clients HTTP/1.1\r\nHost: localhost\r\n\r\n", "\"rtp_packets_sent\":345");
    request(18080, "GET /clients HTTP/1.1\r\nHost: localhost\r\n\r\n", "\"connected_at_unix\":1700000000");
    request(18080, "POST /control/client/disconnect/00000001 HTTP/1.1\r\nHost: localhost\r\nContent-Length: 0\r\n\r\n", "\"disconnected\":true");
    request(18080, "POST /control/client/disconnect/99999999 HTTP/1.1\r\nHost: localhost\r\nContent-Length: 0\r\n\r\n", "404 Not Found");
    request(18080, "POST /control/client/disconnect/bad/session HTTP/1.1\r\nHost: localhost\r\nContent-Length: 0\r\n\r\n", "400 Bad Request");
    request(18080, "GET /control/client/disconnect/00000001 HTTP/1.1\r\nHost: localhost\r\n\r\n", "405 Method Not Allowed");
    request(18080, "GET /snapshot.jpg?t=123 HTTP/1.1\r\nHost: localhost\r\n\r\n", "503 Service Unavailable");
    request(18080, "POST /control/idr HTTP/1.1\r\nHost: localhost\r\nContent-Length: 0\r\n\r\n", "\"control_idr_requests\":1");
    request(18080, "POST /control/record/start HTTP/1.1\r\nHost: localhost\r\nContent-Length: 0\r\n\r\n", "\"recording\":true");
    request(18080, "POST /control/storage/eject HTTP/1.1\r\nHost: localhost\r\nContent-Length: 0\r\n\r\n", "409 Conflict");
    request(18080, "POST /control/record/stop HTTP/1.1\r\nHost: localhost\r\nContent-Length: 0\r\n\r\n", "\"recording\":false");
    request(18080, "POST /control/storage/eject HTTP/1.1\r\nHost: localhost\r\nContent-Length: 0\r\n\r\n", "\"ejected\":true");
    assert(eject_requests == 1);
    request(18080, "POST /control/stream/restart HTTP/1.1\r\nHost: localhost\r\nContent-Length: 0\r\n\r\n", "\"control_restart_requests\":1");
    request(18080, "GET /missing HTTP/1.1\r\nHost: localhost\r\n\r\n", "404 Not Found");
    request(18080, "POST /status HTTP/1.1\r\nHost: localhost\r\n\r\n", "405 Method Not Allowed");
    request(18080, "POST /clients HTTP/1.1\r\nHost: localhost\r\n\r\n", "405 Method Not Allowed");
    assert(idr_requests == 1);
    assert(start_requests == 1);
    assert(stop_requests == 1);
    assert(restart_requests == 1);
    assert(disconnect_requests == 2);
    assert(strcmp(disconnected_session, "99999999") == 0);
    assert(directory_requests == 4);
    assert(policy_requests == 1);
    assert(camera_update_requests == 5);
    http_control_server_stop(&server);
    app_stats_deinit(&stats);
    assert(rmdir(recordings_directory) == 0);
    puts("http_control_server_test: PASS");
    return 0;
}
