#include "app_stats.h"
#include "http_control_server.h"

#include <arpa/inet.h>
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static int idr_requests;
static int start_requests;
static int stop_requests;
static int restart_requests;
static int disconnect_requests;
static char disconnected_session[32];
static app_stats_t *test_stats;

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
    app_stats_update_recording(test_stats, 1, 0, 0, 0, 0, "/tmp/test.h264");
    return 0;
}

static int stop_recording(void *opaque)
{
    (void)opaque;
    stop_requests++;
    app_stats_update_recording(test_stats, 0, 1234, 2, 0, 1, "/tmp/test.h264");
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
    app_stats_t stats;
    http_control_server_t server;
    http_control_server_config_t cfg = {
        .port = 18080,
        .stats = &stats,
        .request_idr = request_idr,
        .start_recording = start_recording,
        .stop_recording = stop_recording,
        .restart_stream = restart_stream,
        .control_opaque = NULL,
        .clients_snapshot = clients_snapshot,
        .disconnect_rtsp_client = disconnect_rtsp_client,
    };
    assert(app_stats_init(&stats) == 0);
    test_stats = &stats;
    app_stats_set_outputs(&stats, 1, 1);
    app_stats_update_pipeline(&stats, 12, 3456, 2, 1, 10, 9, 0, 20);
    assert(http_control_server_start(&server, &cfg) == 0);
    request(18080, "GET / HTTP/1.1\r\nHost: localhost\r\n\r\n", "RK3566 视频控制台");
    request(18080, "GET /status HTTP/1.1\r\nHost: localhost\r\n\r\n", "\"capture\": {\"frames\": 12");
    request(18080, "GET /status HTTP/1.1\r\nHost: localhost\r\n\r\n", "\"active_clients\": 2");
    request(18080, "GET /status HTTP/1.1\r\nHost: localhost\r\n\r\n", "\"playing_clients\": 1");
    request(18080, "GET /status HTTP/1.1\r\nHost: localhost\r\n\r\n", "\"system\": {\"cpu_valid\":");
    request(18080, "GET /status HTTP/1.1\r\nHost: localhost\r\n\r\n", "\"memory_valid\": true");
    request(18080, "GET /status HTTP/1.1\r\nHost: localhost\r\n\r\n", "\"network_download_bytes_per_second\":");
    request(18080, "GET /status HTTP/1.1\r\nHost: localhost\r\n\r\n", "\"network_upload_bytes_per_second\":");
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
    request(18080, "POST /control/record/stop HTTP/1.1\r\nHost: localhost\r\nContent-Length: 0\r\n\r\n", "\"recording\":false");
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
    http_control_server_stop(&server);
    app_stats_deinit(&stats);
    puts("http_control_server_test: PASS");
    return 0;
}
