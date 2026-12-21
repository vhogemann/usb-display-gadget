/*
 * stream_common.h — Shared TCP transport, clock, and host callbacks for NDK streams.
 */

#ifndef ANDROID_STREAM_COMMON_H
#define ANDROID_STREAM_COMMON_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "framebuffer.h"
#include "surface_renderer.h"

/* Host callbacks passed to protocol stream loops to avoid global coupling. */
typedef struct {
    surface_renderer_t *renderer;
    const volatile bool *running;
    void (*set_status)(void *ctx, const char *msg);
    void *ctx;
} stream_host_t;

/* Monotonic wall clock in milliseconds. */
uint64_t stream_monotonic_ms(void);

/* Open a TCP connection to `host:port` with TCP_NODELAY, 4 MiB RCVBUF, 500 ms timeout. */
int stream_connect_tcp(const char *host, int port);

/*
 * Read exactly `len` bytes from `sock` using `poll()` so UI redraw requests
 * (contrast drags, rotation) and shutdown stay responsive even while idle.
 * Returns 0 on success, -1 on EOF, error, or shutdown.
 */
int stream_recv_exact_poll(int sock, uint8_t *buf, size_t len,
                           const dl165_fb_t *fb,
                           const stream_host_t *host);

#endif /* ANDROID_STREAM_COMMON_H */
