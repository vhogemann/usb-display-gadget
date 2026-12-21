/*
 * stream_common.c — Shared TCP transport, clock, and poll-read helpers.
 */

#include "stream_common.h"

#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

uint64_t stream_monotonic_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000L);
}

int stream_connect_tcp(const char *host, int port)
{
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        return -1;
    }

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons((uint16_t)port);
    if (inet_pton(AF_INET, host, &addr.sin_addr) != 1) {
        close(fd);
        return -1;
    }

    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        close(fd);
        return -1;
    }

    int one = 1;
    (void)setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    int rcvbuf = 4 * 1024 * 1024;
    (void)setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof(rcvbuf));

    /* 500 ms recv timeout so our thread notices shutdown quickly. */
    struct timeval tv = {0, 500000};
    (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    return fd;
}

int stream_recv_exact_poll(int sock, uint8_t *buf, size_t len,
                           const dl165_fb_t *fb,
                           const stream_host_t *host)
{
    size_t got = 0U;
    while (got < len && *host->running) {
        struct pollfd pfd;
        pfd.fd = sock;
        pfd.events = POLLIN;
        int prc = poll(&pfd, 1, 50);
        if (prc < 0) {
            if (errno == EINTR) {
                continue;
            }
            return -1;
        }
        if (prc == 0) {
            if (surface_renderer_consume_redraw(host->renderer) && fb) {
                surface_renderer_present(host->renderer, fb, true);
            }
            continue;
        }
        ssize_t n = recv(sock, buf + got, len - got, 0);
        if (n < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
                continue;
            }
            return -1;
        }
        if (n == 0) {
            return -1;
        }
        got += (size_t)n;
    }
    return (got == len) ? 0 : -1;
}
