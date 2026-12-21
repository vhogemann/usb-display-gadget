/*
 * stream_gud.c — Framed `"GUD1"` TCP receiver session with damage-rect coalescing.
 *
 * Rapid bursts of small damage rectangles (common under GNOME/Mutter) are
 * coalesced across a 2 ms quiet gap (capped at ~60 fps) to avoid stalling each
 * tiny strip on a VSync swap and back-pressuring the USB endpoint.
 */

#include "stream_gud.h"

#include <android/log.h>
#include <errno.h>
#include <poll.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>

#include "gud_proto.h"
#include "usbdisp_ipc.h"

#define LOG_TAG "DL165Android"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO,  LOG_TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, LOG_TAG, __VA_ARGS__)

static void update_gud_stats(uint64_t *last_stat_ms,
                             uint32_t *frames_this_sec,
                             uint64_t *bytes_this_sec,
                             const dl165_fb_t *fb,
                             const stream_host_t *host)
{
    uint64_t now = stream_monotonic_ms();
    if (now - *last_stat_ms < 1000ULL) {
        return;
    }
    double mbps = (double)(*bytes_this_sec) / (1024.0 * 1024.0);
    char msg[160];
    if (fb->blanked) {
        snprintf(msg, sizeof(msg), "Display off / standby — waiting for host...");
    } else {
        snprintf(msg, sizeof(msg), "GUD LIVE • %ux%u • %u fps • %.2f MiB/s",
                 fb->width, fb->height, *frames_this_sec, mbps);
    }
    host->set_status(host->ctx, msg);
    *frames_this_sec = 0U;
    *bytes_this_sec = 0U;
    *last_stat_ms = now;
}

/*
 * Wait for the next GUD1 header while coalescing rapid damage-rect bursts
 * (2 ms quiet gap -> single VSync present) and keeping idle HUD stats live.
 * Returns 0 once `hdr_wire[0..27]` is filled, -1 on EOF/error/shutdown.
 */
static int recv_gud_header_coalesced(int sock,
                                     uint8_t hdr_wire[USBDISP_IPC_HEADER_SIZE],
                                     dl165_fb_t *fb,
                                     const stream_host_t *host,
                                     bool *has_pending_present,
                                     uint64_t *last_present_ms,
                                     uint64_t *last_stat_ms,
                                     uint32_t *frames_this_sec,
                                     uint64_t *bytes_this_sec)
{
    size_t got = 0U;
    while (got < USBDISP_IPC_HEADER_SIZE && *host->running) {
        struct pollfd pfd;
        pfd.fd = sock;
        pfd.events = POLLIN;
        int timeout_ms = *has_pending_present ? 2 : 50;
        int prc = poll(&pfd, 1, timeout_ms);
        if (prc < 0) {
            if (errno == EINTR) {
                continue;
            }
            return -1;
        }
        if (prc == 0) {
            bool need_redraw = surface_renderer_consume_redraw(host->renderer);
            if (*has_pending_present || need_redraw) {
                surface_renderer_present(host->renderer, fb, need_redraw);
                if (*has_pending_present) {
                    dl165_fb_reset_dirty(fb);
                    (*frames_this_sec)++;
                    *has_pending_present = false;
                }
                *last_present_ms = stream_monotonic_ms();
            }
            update_gud_stats(last_stat_ms, frames_this_sec, bytes_this_sec, fb, host);
            continue;
        }
        ssize_t n = recv(sock, hdr_wire + got, USBDISP_IPC_HEADER_SIZE - got, 0);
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
    return (got == USBDISP_IPC_HEADER_SIZE) ? 0 : -1;
}

void stream_run_gud_session(int sock, const uint8_t probe[4],
                            dl165_fb_t *fb, const stream_host_t *host)
{
    uint8_t *payload_buf = malloc(GUD_MAX_BUFFER_SIZE);
    uint8_t *lz4_scratch = malloc(GUD_MAX_BUFFER_SIZE);
    if (!payload_buf || !lz4_scratch) {
        LOGE("Failed to allocate GUD receiver buffers");
        free(payload_buf);
        free(lz4_scratch);
        host->set_status(host->ctx, "Error: out of memory (GUD)");
        return;
    }

    LOGI("Detected GUD1 framed stream");
    host->set_status(host->ctx, "GUD connected — waiting for first frame...");

    uint64_t last_present_ms = stream_monotonic_ms();
    uint64_t last_stat_ms = last_present_ms;
    uint32_t frames_this_sec = 0U;
    uint64_t bytes_this_sec = 0U;
    bool has_pending_present = false;
    bool have_first_hdr = true;

    while (*host->running) {
        uint8_t hdr_wire[USBDISP_IPC_HEADER_SIZE];
        if (have_first_hdr) {
            memcpy(hdr_wire, probe, 4U);
            if (stream_recv_exact_poll(sock, hdr_wire + 4U, USBDISP_IPC_HEADER_SIZE - 4U,
                                       fb, host) != 0) {
                break;
            }
            have_first_hdr = false;
        } else {
            if (recv_gud_header_coalesced(sock, hdr_wire, fb, host,
                                          &has_pending_present, &last_present_ms,
                                          &last_stat_ms, &frames_this_sec,
                                          &bytes_this_sec) != 0) {
                break;
            }
        }

        usbdisp_ipc_header_t hdr;
        if (usbdisp_ipc_unpack(hdr_wire, &hdr) != 0) {
            LOGE("Invalid GUD1 header magic — closing stream");
            break;
        }
        bytes_this_sec += USBDISP_IPC_HEADER_SIZE;

        if (hdr.type == USBDISP_IPC_MODE) {
            if (hdr.width > 0U && hdr.height > 0U) {
                dl165_fb_resize(fb, hdr.width, hdr.height);
                surface_renderer_present(host->renderer, fb, true);
                dl165_fb_reset_dirty(fb);
                has_pending_present = false;
                last_present_ms = stream_monotonic_ms();
            }
        } else if (hdr.type == USBDISP_IPC_BLANK) {
            bool blanked = (hdr.flags & USBDISP_IPC_FLAG_BLANKED) != 0U;
            if (blanked) {
                surface_renderer_clear_and_blank(host->renderer, fb);
                has_pending_present = false;
                last_present_ms = stream_monotonic_ms();
            } else {
                fb->blanked = false;
            }
        } else if (hdr.type == USBDISP_IPC_RECT) {
            if (hdr.payload_len > GUD_MAX_BUFFER_SIZE) {
                LOGE("GUD rect payload too large: %u", hdr.payload_len);
                break;
            }
            if (hdr.payload_len > 0U &&
                stream_recv_exact_poll(sock, payload_buf, hdr.payload_len, fb, host) != 0) {
                break;
            }
            bytes_this_sec += hdr.payload_len;
            bool is_lz4 = (hdr.flags & USBDISP_IPC_FLAG_LZ4) != 0U;
            if (gud_proto_apply_rect(fb, hdr.x, hdr.y, hdr.width, hdr.height,
                                     is_lz4, payload_buf, hdr.payload_len,
                                     lz4_scratch, GUD_MAX_BUFFER_SIZE) == 0) {
                fb->blanked = false;
                has_pending_present = true;
                uint64_t now = stream_monotonic_ms();
                bool is_full_frame = (hdr.x == 0U && hdr.y == 0U &&
                                      hdr.width == fb->width && hdr.height == fb->height);
                if (is_full_frame || now - last_present_ms >= 16ULL) {
                    surface_renderer_present(host->renderer, fb, is_full_frame);
                    dl165_fb_reset_dirty(fb);
                    has_pending_present = false;
                    last_present_ms = now;
                    frames_this_sec++;
                }
            } else {
                uint8_t h[8] = {0};
                size_t hn = (hdr.payload_len < 8U) ? hdr.payload_len : 8U;
                if (hn > 0U) {
                    memcpy(h, payload_buf, hn);
                }
                LOGE("Failed to apply GUD rect (%u,%u %ux%u lz4=%d len=%u head=%02x%02x%02x%02x%02x%02x%02x%02x)",
                     hdr.x, hdr.y, hdr.width, hdr.height,
                     is_lz4 ? 1 : 0, hdr.payload_len,
                     h[0], h[1], h[2], h[3], h[4], h[5], h[6], h[7]);
            }
        } else if (hdr.payload_len > 0U) {
            /* Drain unknown packet payload cleanly if small enough. */
            if (hdr.payload_len > GUD_MAX_BUFFER_SIZE ||
                stream_recv_exact_poll(sock, payload_buf, hdr.payload_len, fb, host) != 0) {
                break;
            }
        }

        if (surface_renderer_consume_redraw(host->renderer)) {
            surface_renderer_present(host->renderer, fb, true);
            if (has_pending_present) {
                dl165_fb_reset_dirty(fb);
                frames_this_sec++;
                has_pending_present = false;
            }
            last_present_ms = stream_monotonic_ms();
        }

        update_gud_stats(&last_stat_ms, &frames_this_sec, &bytes_this_sec, fb, host);
    }

    free(lz4_scratch);
    free(payload_buf);
}
