/*
 * tcp_bridge.h — Localhost TCP stream bridge (`127.0.0.1:5565`) to Android app.
 *
 * Forwards either:
 *   - Raw DisplayLink `0xAF` bulk chunks (plus synthetic modeset / Huffman replay), or
 *   - Framed 28-byte `"GUD1"` IPC packets (MODE, BLANK, RECT + payload).
 *
 * Completely decoupled from Linux FunctionFS so USB and IPC stay independent.
 */

#ifndef DAEMON_TCP_BRIDGE_H
#define DAEMON_TCP_BRIDGE_H

#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "framebuffer.h"

typedef struct {
    pthread_mutex_t              lock;
    int                          listen_fd;
    int                          client_fd;
    uint16_t                     port;
    bool                         is_gud_mode;
    const volatile sig_atomic_t *running;

    /* Cached latest `0xAF 0xE0` Huffman table so late-joining clients get it too. */
    uint8_t                      huff_pkt[5120];
    size_t                       huff_pkt_len;
} tcp_bridge_t;

/* Listen on `127.0.0.1:port` (or disable when `port == 0`). Returns 0 on success. */
int tcp_bridge_init(tcp_bridge_t *br, uint16_t port, bool is_gud_mode,
                    const volatile sig_atomic_t *running);

/* Close client/listener sockets and destroy internal lock. */
void tcp_bridge_close(tcp_bridge_t *br);

/* Non-blocking accept; replays current mode (and cached Huffman table) on connect. */
void tcp_bridge_poll_accept(tcp_bridge_t *br, const dl165_fb_t *fb);

/* Return true if a receiver client is currently connected. */
bool tcp_bridge_has_client(tcp_bridge_t *br);

/* DL-165 raw stream helpers. */
void tcp_bridge_send_all(tcp_bridge_t *br, const uint8_t *data, size_t len);
void tcp_bridge_cache_huff(tcp_bridge_t *br, const uint8_t *data, size_t len);
void tcp_bridge_send_blank(tcp_bridge_t *br, bool blanked);

/* GUD1 framed IPC helpers. */
void tcp_bridge_send_gud_mode(tcp_bridge_t *br, uint32_t width, uint32_t height);
void tcp_bridge_send_gud_blank(tcp_bridge_t *br, bool blanked);
void tcp_bridge_send_gud_rect(tcp_bridge_t *br,
                              uint32_t x, uint32_t y,
                              uint32_t width, uint32_t height,
                              bool is_lz4,
                              const uint8_t *payload, uint32_t payload_len);

#endif /* DAEMON_TCP_BRIDGE_H */
