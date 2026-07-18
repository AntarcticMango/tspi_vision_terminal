#include "rtsp_h264_server.h"

#include <arpa/inet.h>
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

static double monotonic_seconds(void)
{
    struct timespec ts;
    assert(clock_gettime(CLOCK_MONOTONIC, &ts) == 0);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1000000000.0;
}

int main(void)
{
    rtsp_h264_server_t server;
    rtsp_h264_clients_snapshot_t snapshot;
    rtsp_h264_client_t *client;
    struct sockaddr_in peer;
    struct sockaddr_in rtp;

    memset(&server, 0, sizeof(server));
    assert(pthread_mutex_init(&server.mutex, NULL) == 0);
    server.mutex_initialized = 1;

    client = &server.clients[0];
    client->fd = -1;
    client->active = 1;
    client->playing = 1;
    client->connected_monotonic = monotonic_seconds() - 5.0;
    client->connected_at_unix = 1700000000;
    client->rtp_packets_sent = 1234;
    snprintf(client->session_id, sizeof(client->session_id), "00000042");

    memset(&peer, 0, sizeof(peer));
    peer.sin_family = AF_INET;
    peer.sin_port = htons(54321);
    assert(inet_pton(AF_INET, "192.168.10.55", &peer.sin_addr) == 1);
    memcpy(&client->peer_addr, &peer, sizeof(peer));
    client->peer_addr_len = sizeof(peer);

    rtp = peer;
    rtp.sin_port = htons(15000);
    memcpy(&client->rtp_addr, &rtp, sizeof(rtp));
    client->rtp_addr_len = sizeof(rtp);

    assert(rtsp_h264_server_clients_snapshot(&server, &snapshot) == 0);
    assert(snapshot.capacity == RTSP_H264_MAX_CLIENTS);
    assert(snapshot.active_clients == 1);
    assert(snapshot.playing_clients == 1);
    assert(snapshot.client_count == 1);
    assert(strcmp(snapshot.clients[0].ip, "192.168.10.55") == 0);
    assert(snapshot.clients[0].rtsp_port == 54321);
    assert(snapshot.clients[0].rtp_port == 15000);
    assert(strcmp(snapshot.clients[0].session_id, "00000042") == 0);
    assert(strcmp(snapshot.clients[0].state, "playing") == 0);
    assert(snapshot.clients[0].rtp_packets_sent == 1234);
    assert(snapshot.clients[0].connected_at_unix == 1700000000);
    assert(snapshot.clients[0].connected_seconds >= 4.0);
    assert(snapshot.clients[0].connected_seconds < 10.0);

    assert(rtsp_h264_server_disconnect_client(&server, "00000042") == 0);
    assert(rtsp_h264_server_clients_snapshot(&server, &snapshot) == 0);
    assert(snapshot.active_clients == 0);
    assert(snapshot.playing_clients == 0);
    assert(snapshot.client_count == 0);
    assert(rtsp_h264_server_disconnect_client(&server, "00000042") ==
           RTSP_H264_CLIENT_NOT_FOUND);

    server.mutex_initialized = 0;
    assert(pthread_mutex_destroy(&server.mutex) == 0);
    puts("rtsp_client_snapshot_test: PASS");
    return 0;
}
