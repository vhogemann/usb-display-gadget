/*
 * tcp_bridge.c — Localhost TCP stream bridge (`127.0.0.1:5565`) to Android app.
 */

#define _POSIX_C_SOURCE 200809L

#include "tcp_bridge.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include "dl165_proto.h"
#include "usbdisp_ipc.h"

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

static inline bool is_running(const tcp_bridge_t *br)
{
    return !br->running || (*br->running != 0);
}

int tcp_bridge_init(tcp_bridge_t *br, uint16_t port, bool is_gud_mode,
                    const volatile sig_atomic_t *running)
{
    pthread_mutex_init(&br->lock, NULL);
    br->listen_fd = -1;
    br->client_fd = -1;
    br->port = port;
    br->is_gud_mode = is_gud_mode;
    br->running = running;
    br->huff_pkt_len = 0U;
    if (port == 0U) {
        return 0;
    }

    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        perror("[dl165d] tcp socket");
        return -1;
    }
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0) {
        perror("[dl165d] tcp nonblock");
        close(fd);
        return -1;
    }
    int one = 1;
    (void)setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        perror("[dl165d] tcp bind");
        close(fd);
        return -1;
    }
    if (listen(fd, 1) < 0) {
        perror("[dl165d] tcp listen");
        close(fd);
        return -1;
    }

    br->listen_fd = fd;
    fprintf(stderr, "[dl165d] TCP raw-stream bridge listening on 127.0.0.1:%u\n", port);
    return 0;
}

/* Caller must hold `br->lock`. */
static void tcp_bridge_send_all_locked(tcp_bridge_t *br, const uint8_t *data, size_t len)
{
    if (br->client_fd < 0 || len == 0U) {
        return;
    }
    size_t sent = 0U;
    while (sent < len && is_running(br)) {
        ssize_t w = send(br->client_fd, data + sent, len - sent, MSG_NOSIGNAL);
        if (w < 0) {
            if (errno == EINTR) {
                continue;
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                /* Wait briefly if the Android client is catching up. */
                struct timespec ts = {0, 1000000}; /* 1 ms */
                nanosleep(&ts, NULL);
                continue;
            }
            fprintf(stderr, "[dl165d] TCP bridge client disconnected (%s)\n", strerror(errno));
            close(br->client_fd);
            br->client_fd = -1;
            return;
        }
        sent += (size_t)w;
    }
}

void tcp_bridge_send_all(tcp_bridge_t *br, const uint8_t *data, size_t len)
{
    pthread_mutex_lock(&br->lock);
    tcp_bridge_send_all_locked(br, data, len);
    pthread_mutex_unlock(&br->lock);
}

bool tcp_bridge_has_client(tcp_bridge_t *br)
{
    pthread_mutex_lock(&br->lock);
    bool attached = (br->client_fd >= 0);
    pthread_mutex_unlock(&br->lock);
    return attached;
}

void tcp_bridge_cache_huff(tcp_bridge_t *br, const uint8_t *data, size_t len)
{
    if (len == 0U || len > sizeof(br->huff_pkt)) {
        return;
    }
    pthread_mutex_lock(&br->lock);
    memcpy(br->huff_pkt, data, len);
    br->huff_pkt_len = len;
    pthread_mutex_unlock(&br->lock);
}

void tcp_bridge_send_blank(tcp_bridge_t *br, bool blanked)
{
    uint8_t blank_pkt[] = {
        DL165_MSG_BULK, DL165_CMD_WRITEREG, DL165_REG_BLANKMODE,
        (uint8_t)(blanked ? 0x01U : 0x00U),
    };
    tcp_bridge_send_all(br, blank_pkt, sizeof(blank_pkt));
}

/* Caller must hold `br->lock`. */
static void tcp_bridge_send_gud_mode_locked(tcp_bridge_t *br, uint32_t width, uint32_t height)
{
    usbdisp_ipc_header_t hdr = {
        .magic = USBDISP_IPC_MAGIC,
        .type = USBDISP_IPC_MODE,
        .flags = 0U,
        .x = 0U,
        .y = 0U,
        .width = width,
        .height = height,
        .payload_len = 0U,
    };
    uint8_t wire[USBDISP_IPC_HEADER_SIZE];
    usbdisp_ipc_pack(&hdr, wire);
    tcp_bridge_send_all_locked(br, wire, sizeof(wire));
}

void tcp_bridge_send_gud_mode(tcp_bridge_t *br, uint32_t width, uint32_t height)
{
    pthread_mutex_lock(&br->lock);
    tcp_bridge_send_gud_mode_locked(br, width, height);
    pthread_mutex_unlock(&br->lock);
}

/* Caller must hold `br->lock`. */
static void tcp_bridge_send_gud_blank_locked(tcp_bridge_t *br, bool blanked)
{
    usbdisp_ipc_header_t hdr = {
        .magic = USBDISP_IPC_MAGIC,
        .type = USBDISP_IPC_BLANK,
        .flags = blanked ? USBDISP_IPC_FLAG_BLANKED : 0U,
        .x = 0U,
        .y = 0U,
        .width = 0U,
        .height = 0U,
        .payload_len = 0U,
    };
    uint8_t wire[USBDISP_IPC_HEADER_SIZE];
    usbdisp_ipc_pack(&hdr, wire);
    tcp_bridge_send_all_locked(br, wire, sizeof(wire));
}

void tcp_bridge_send_gud_blank(tcp_bridge_t *br, bool blanked)
{
    pthread_mutex_lock(&br->lock);
    tcp_bridge_send_gud_blank_locked(br, blanked);
    pthread_mutex_unlock(&br->lock);
}

void tcp_bridge_send_gud_rect(tcp_bridge_t *br,
                              uint32_t x, uint32_t y,
                              uint32_t width, uint32_t height,
                              bool is_lz4,
                              const uint8_t *payload, uint32_t payload_len)
{
    usbdisp_ipc_header_t hdr = {
        .magic = USBDISP_IPC_MAGIC,
        .type = USBDISP_IPC_RECT,
        .flags = is_lz4 ? USBDISP_IPC_FLAG_LZ4 : 0U,
        .x = x,
        .y = y,
        .width = width,
        .height = height,
        .payload_len = payload_len,
    };
    uint8_t wire[USBDISP_IPC_HEADER_SIZE];
    usbdisp_ipc_pack(&hdr, wire);
    pthread_mutex_lock(&br->lock);
    tcp_bridge_send_all_locked(br, wire, sizeof(wire));
    if (br->client_fd >= 0 && payload_len > 0U) {
        tcp_bridge_send_all_locked(br, payload, payload_len);
    }
    pthread_mutex_unlock(&br->lock);
}

void tcp_bridge_poll_accept(tcp_bridge_t *br, const dl165_fb_t *fb)
{
    pthread_mutex_lock(&br->lock);
    if (br->listen_fd < 0 || br->client_fd >= 0) {
        pthread_mutex_unlock(&br->lock);
        return;
    }
    int cfd = accept(br->listen_fd, NULL, NULL);
    if (cfd < 0) {
        pthread_mutex_unlock(&br->lock);
        return;
    }
    int one = 1;
    (void)setsockopt(cfd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    int sndbuf = 4 * 1024 * 1024;
    (void)setsockopt(cfd, SOL_SOCKET, SO_SNDBUF, &sndbuf, sizeof(sndbuf));
    br->client_fd = cfd;
    fprintf(stderr, "[dl165d] TCP bridge client connected! Replaying mode %ux%u (%s)\n",
            fb->width, fb->height, br->is_gud_mode ? "GUD" : "DL-165");

    if (br->is_gud_mode) {
        tcp_bridge_send_gud_mode_locked(br, fb->width, fb->height);
        tcp_bridge_send_gud_blank_locked(br, fb->blanked);
        pthread_mutex_unlock(&br->lock);
        return;
    }

    /* Send synthetic DisplayLink modeset registers so late-joining clients resize immediately. */
    uint8_t mode_pkt[] = {
        DL165_MSG_BULK, DL165_CMD_WRITEREG, DL165_REG_VIDREG_LOCK, 0xFF,
        DL165_MSG_BULK, DL165_CMD_WRITEREG, DL165_REG_HPIXELS_HI,  (uint8_t)((fb->width  >> 8) & 0xFFU),
        DL165_MSG_BULK, DL165_CMD_WRITEREG, DL165_REG_HPIXELS_LO,  (uint8_t)( fb->width        & 0xFFU),
        DL165_MSG_BULK, DL165_CMD_WRITEREG, DL165_REG_VPIXELS_HI,  (uint8_t)((fb->height >> 8) & 0xFFU),
        DL165_MSG_BULK, DL165_CMD_WRITEREG, DL165_REG_VPIXELS_LO,  (uint8_t)( fb->height       & 0xFFU),
        DL165_MSG_BULK, DL165_CMD_WRITEREG, DL165_REG_BLANKMODE,   (uint8_t)(fb->blanked ? 1 : 0),
        DL165_MSG_BULK, DL165_CMD_WRITEREG, DL165_REG_VIDREG_LOCK, 0x00,
    };
    tcp_bridge_send_all_locked(br, mode_pkt, sizeof(mode_pkt));
    if (br->huff_pkt_len > 0U) {
        fprintf(stderr, "[dl165d] Replaying cached Huffman table (%zu bytes)\n",
                br->huff_pkt_len);
        tcp_bridge_send_all_locked(br, br->huff_pkt, br->huff_pkt_len);
    }
    pthread_mutex_unlock(&br->lock);
}

void tcp_bridge_close(tcp_bridge_t *br)
{
    pthread_mutex_lock(&br->lock);
    if (br->client_fd >= 0) {
        close(br->client_fd);
    }
    if (br->listen_fd >= 0) {
        close(br->listen_fd);
    }
    br->client_fd = -1;
    br->listen_fd = -1;
    pthread_mutex_unlock(&br->lock);
    pthread_mutex_destroy(&br->lock);
}
