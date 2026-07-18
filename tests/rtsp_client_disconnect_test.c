#include "rtsp_h264_server.h"

#include <arpa/inet.h>
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

static int wait_for_active(rtsp_h264_server_t *server, int expected,
                           rtsp_h264_clients_snapshot_t *snapshot)
{
    const struct timespec delay = {.tv_sec = 0, .tv_nsec = 10000000};
    for (int i = 0; i < 300; i++) {
        if (rtsp_h264_server_clients_snapshot(server, snapshot) == 0 &&
            snapshot->active_clients == expected) {
            return 0;
        }
        nanosleep(&delay, NULL);
    }
    return -1;
}

int main(void)
{
    rtsp_h264_server_t server;
    rtsp_h264_server_config_t cfg;
    rtsp_h264_clients_snapshot_t snapshot;
    struct sockaddr_in addr;
    int fd;

    memset(&cfg, 0, sizeof(cfg));
    cfg.port = 18554;
    cfg.path = "live";
    cfg.fps = 30;
    assert(rtsp_h264_server_init(&server, &cfg) == 0);

    fd = socket(AF_INET, SOCK_STREAM, 0);
    assert(fd >= 0);
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons((uint16_t)cfg.port);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    assert(connect(fd, (struct sockaddr *)&addr, sizeof(addr)) == 0);

    assert(wait_for_active(&server, 1, &snapshot) == 0);
    assert(snapshot.client_count == 1);
    assert(strcmp(snapshot.clients[0].ip, "127.0.0.1") == 0);
    assert(snapshot.clients[0].connected_at_unix > 0);

    assert(rtsp_h264_server_disconnect_client(
               &server, snapshot.clients[0].session_id) == 0);
    assert(rtsp_h264_server_clients_snapshot(&server, &snapshot) == 0);
    assert(snapshot.active_clients == 0);
    assert(snapshot.client_count == 0);
    close(fd);

    rtsp_h264_server_deinit(&server);
    puts("rtsp_client_disconnect_test: PASS");
    return 0;
}
