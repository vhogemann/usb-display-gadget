/*
 * jni_bridge.c — Android NDK receiver & RGB565 Surface renderer for DL-165.
 *
 * Data flow inside Android:
 *   1. Connects to the DisplayLink stream on `127.0.0.1:5565` (forwarded over
 *      USB via `adb reverse tcp:5565 tcp:5565` in Phase 2, or a local Unix/TCP
 *      socket from `dl165d` on the tablet in Phase 4).
 *   2. Feeds raw `0xAF` DisplayLink bytes directly into our shared C11 decoder
 *      (`core/dl165_proto.c`), which updates `dl165_fb_t` (little-endian RGB565).
 *   3. Presents the decoded RGB565 framebuffer directly onto the Android
 *      SurfaceView via `ANativeWindow_lock()` + row memcpy + `unlockAndPost()`.
 *      Android's SurfaceFlinger hardware-scales the RGB565 buffer (e.g. 1280x800)
 *      to fill the 1920x1200 tablet panel automatically with zero GLES shader
 *      overhead!
 */

#include <android/log.h>
#include <android/native_window.h>
#include <android/native_window_jni.h>
#include <arpa/inet.h>
#include <errno.h>
#include <jni.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include "dl165_proto.h"
#include "framebuffer.h"
#include "gud_proto.h"
#include "usbdisp_ipc.h"

#define LOG_TAG "DL165Android"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO,  LOG_TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, LOG_TAG, __VA_ARGS__)

typedef struct {
    pthread_mutex_t lock;
    pthread_t       thread;
    bool            running;
    bool            thread_started;

    ANativeWindow  *window;
    char            host[64];
    int             port;

    /* Live status string shown in MainActivity's top-left HUD pill. */
    char            status_text[160];

    /* Display contrast adjustment (50..200%, 100% = zero-overhead memcpy bypass). */
    int             contrast_percent;
    uint16_t        contrast_lut[65536];
    bool            redraw_requested;
} receiver_state_t;

static receiver_state_t g_state = {
    .lock = PTHREAD_MUTEX_INITIALIZER,
    .running = false,
    .thread_started = false,
    .window = NULL,
    .status_text = "Idle",
    .contrast_percent = 100,
    .redraw_requested = false,
};

/*
 * Precompute a 65,536-entry RGB565 lookup table for contrast scaling.
 * Must be called with `g_state.lock` held.
 */
static void rebuild_contrast_lut(int percent)
{
    if (percent < 50) percent = 50;
    if (percent > 200) percent = 200;
    if (percent == 100) {
        return; /* Fast memcpy path bypasses the LUT completely. */
    }

    const float scale = (float)percent / 100.0f;
    for (uint32_t px = 0U; px < 65536U; px++) {
        uint32_t r = (px >> 11) & 0x1FU;
        uint32_t g = (px >> 5)  & 0x3FU;
        uint32_t b =  px        & 0x1FU;

        float fr = ((float)r - 15.5f) * scale + 15.5f;
        float fg = ((float)g - 31.5f) * scale + 31.5f;
        float fb = ((float)b - 15.5f) * scale + 15.5f;

        uint32_t nr = (fr < 0.0f) ? 0U : (fr >= 31.0f ? 31U : (uint32_t)(fr + 0.5f));
        uint32_t ng = (fg < 0.0f) ? 0U : (fg >= 63.0f ? 63U : (uint32_t)(fg + 0.5f));
        uint32_t nb = (fb < 0.0f) ? 0U : (fb >= 31.0f ? 31U : (uint32_t)(fb + 0.5f));

        g_state.contrast_lut[px] = (uint16_t)((nr << 11) | (ng << 5) | nb);
    }
}

static uint64_t monotonic_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000L);
}

static void set_status(const char *msg)
{
    pthread_mutex_lock(&g_state.lock);
    snprintf(g_state.status_text, sizeof(g_state.status_text), "%s", msg);
    pthread_mutex_unlock(&g_state.lock);
}

/*
 * Blit our decoded RGB565 framebuffer into the Android Surface.
 *
 * `ANativeWindow_Buffer.stride` may be wider than `fb->width` for GPU row
 * alignment, so we copy row-by-row (`height` rows of `width * 2` bytes).
 */
static void present_framebuffer(ANativeWindow *win,
                                const dl165_fb_t *fb,
                                uint32_t *cur_win_w,
                                uint32_t *cur_win_h,
                                bool force_full)
{
    if (!win || fb->width == 0 || fb->height == 0) {
        return;
    }

    bool geom_changed = false;
    if (fb->width != *cur_win_w || fb->height != *cur_win_h) {
        /* Tell Android our buffer resolution & RGB565 pixel format. */
        int rc = ANativeWindow_setBuffersGeometry(win,
                                                  (int32_t)fb->width,
                                                  (int32_t)fb->height,
                                                  WINDOW_FORMAT_RGB_565);
        if (rc != 0) {
            LOGE("ANativeWindow_setBuffersGeometry(%ux%u) failed: %d",
                 fb->width, fb->height, rc);
            return;
        }
        *cur_win_w = fb->width;
        *cur_win_h = fb->height;
        geom_changed = true;
        LOGI("Configured ANativeWindow geometry: %ux%u RGB565", fb->width, fb->height);
    }

    bool use_dirty = !geom_changed && !force_full && !fb->blanked &&
                     fb->has_dirty && fb->dirty_x2 > fb->dirty_x1 && fb->dirty_y2 > fb->dirty_y1;
    ARect dirty;
    if (use_dirty) {
        dirty.left   = (int32_t)fb->dirty_x1;
        dirty.top    = (int32_t)fb->dirty_y1;
        dirty.right  = (int32_t)fb->dirty_x2;
        dirty.bottom = (int32_t)fb->dirty_y2;
    }

    ANativeWindow_Buffer out;
    if (ANativeWindow_lock(win, &out, use_dirty ? &dirty : NULL) != 0) {
        return;
    }

    uint16_t *dst = (uint16_t *)out.bits;
    const uint32_t copy_w = (fb->width  < (uint32_t)out.width)  ? fb->width  : (uint32_t)out.width;
    const uint32_t copy_h = (fb->height < (uint32_t)out.height) ? fb->height : (uint32_t)out.height;

    uint32_t x0 = 0U, y0 = 0U, x1 = copy_w, y1 = copy_h;
    if (use_dirty) {
        /* SurfaceFlinger may expand `dirty` (e.g. buffer age); obey its returned box. */
        if (dirty.left > 0) x0 = (uint32_t)dirty.left;
        if (dirty.top  > 0) y0 = (uint32_t)dirty.top;
        if (dirty.right > 0 && (uint32_t)dirty.right < x1) x1 = (uint32_t)dirty.right;
        if (dirty.bottom > 0 && (uint32_t)dirty.bottom < y1) y1 = (uint32_t)dirty.bottom;
        if (x0 >= x1 || y0 >= y1) {
            x0 = 0U; y0 = 0U; x1 = copy_w; y1 = copy_h;
        }
    }
    const uint32_t rect_w = x1 - x0;

    if (fb->blanked) {
        for (uint32_t y = 0; y < copy_h; y++) {
            memset(&dst[(size_t)y * (size_t)out.stride], 0, (size_t)copy_w * sizeof(uint16_t));
        }
    } else {
        pthread_mutex_lock(&g_state.lock);
        const int contrast = g_state.contrast_percent;
        if (contrast == 100) {
            pthread_mutex_unlock(&g_state.lock);
            for (uint32_t y = y0; y < y1; y++) {
                memcpy(&dst[(size_t)y * (size_t)out.stride + x0],
                       &fb->pixels[(size_t)y * (size_t)fb->width + x0],
                       (size_t)rect_w * sizeof(uint16_t));
            }
        } else {
            /* Keep g_state.lock held so contrast_lut cannot tear mid-frame. */
            const uint16_t *lut = g_state.contrast_lut;
            for (uint32_t y = y0; y < y1; y++) {
                uint16_t *dst_row = &dst[(size_t)y * (size_t)out.stride + x0];
                const uint16_t *src_row = &fb->pixels[(size_t)y * (size_t)fb->width + x0];
                for (uint32_t x = 0; x < rect_w; x++) {
                    dst_row[x] = lut[src_row[x]];
                }
            }
            pthread_mutex_unlock(&g_state.lock);
        }
    }

    ANativeWindow_unlockAndPost(win);
}

/* Open a TCP connection to `host:port` with a 1-second receive timeout. */
static int connect_tcp(const char *host, int port)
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

/*
 * Read exactly `len` bytes from `sock` using `poll()` so UI redraw requests
 * (contrast drags, rotation) and shutdown stay responsive even while idle.
 * Returns 0 on success, -1 on EOF, error, or shutdown.
 */
static int recv_exact_poll(int sock, uint8_t *buf, size_t len,
                           const dl165_fb_t *fb,
                           uint32_t *cur_win_w, uint32_t *cur_win_h)
{
    size_t got = 0U;
    while (got < len && g_state.running) {
        struct pollfd pfd;
        pfd.fd = sock;
        pfd.events = POLLIN;
        int prc = poll(&pfd, 1, 50);
        if (prc < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (prc == 0) {
            pthread_mutex_lock(&g_state.lock);
            bool need_redraw = g_state.redraw_requested;
            g_state.redraw_requested = false;
            pthread_mutex_unlock(&g_state.lock);
            if (need_redraw && fb) {
                present_framebuffer(g_state.window, fb, cur_win_w, cur_win_h, true);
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

static void update_gud_stats(uint64_t *last_stat_ms,
                             uint32_t *frames_this_sec,
                             uint64_t *bytes_this_sec,
                             const dl165_fb_t *fb)
{
    uint64_t now = monotonic_ms();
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
    set_status(msg);
    *frames_this_sec = 0U;
    *bytes_this_sec = 0U;
    *last_stat_ms = now;
}

/*
 * Wait for the next GUD1 header while coalescing rapid damage-rect bursts
 * (3 ms quiet gap -> single VSync present) and keeping idle HUD stats live.
 * Returns 0 once `hdr_wire[0..27]` is filled, -1 on EOF/error/shutdown.
 */
static int recv_gud_header_coalesced(int sock,
                                     uint8_t hdr_wire[USBDISP_IPC_HEADER_SIZE],
                                     dl165_fb_t *fb,
                                     uint32_t *cur_win_w,
                                     uint32_t *cur_win_h,
                                     bool *has_pending_present,
                                     uint64_t *last_present_ms,
                                     uint64_t *last_stat_ms,
                                     uint32_t *frames_this_sec,
                                     uint64_t *bytes_this_sec)
{
    size_t got = 0U;
    while (got < USBDISP_IPC_HEADER_SIZE && g_state.running) {
        struct pollfd pfd;
        pfd.fd = sock;
        pfd.events = POLLIN;
        int timeout_ms = *has_pending_present ? 2 : 50;
        int prc = poll(&pfd, 1, timeout_ms);
        if (prc < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (prc == 0) {
            pthread_mutex_lock(&g_state.lock);
            bool need_redraw = g_state.redraw_requested;
            g_state.redraw_requested = false;
            pthread_mutex_unlock(&g_state.lock);

            if (*has_pending_present || need_redraw) {
                present_framebuffer(g_state.window, fb, cur_win_w, cur_win_h, need_redraw);
                if (*has_pending_present) {
                    dl165_fb_reset_dirty(fb);
                    (*frames_this_sec)++;
                    *has_pending_present = false;
                }
                *last_present_ms = monotonic_ms();
            }
            update_gud_stats(last_stat_ms, frames_this_sec, bytes_this_sec, fb);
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

/*
 * Framed GUD receiver session (`"GUD1"` 28-byte LE header + payload).
 * Rapid bursts of small damage rectangles (common under GNOME/Mutter) are
 * coalesced across a 3 ms quiet gap (capped at ~60 fps) to avoid stalling
 * each tiny strip on a VSync swap and back-pressuring the USB endpoint.
 */
static void run_gud_session(int sock, const uint8_t probe[4],
                            dl165_fb_t *fb, uint32_t *cur_win_w, uint32_t *cur_win_h)
{
    uint8_t *payload_buf = malloc(GUD_MAX_BUFFER_SIZE);
    uint8_t *lz4_scratch = malloc(GUD_MAX_BUFFER_SIZE);
    if (!payload_buf || !lz4_scratch) {
        LOGE("Failed to allocate GUD receiver buffers");
        free(payload_buf);
        free(lz4_scratch);
        set_status("Error: out of memory (GUD)");
        return;
    }

    LOGI("Detected GUD1 framed stream");
    set_status("GUD connected — waiting for first frame...");

    uint64_t last_present_ms = monotonic_ms();
    uint64_t last_stat_ms = last_present_ms;
    uint32_t frames_this_sec = 0U;
    uint64_t bytes_this_sec = 0U;
    bool has_pending_present = false;
    bool have_first_hdr = true;

    while (g_state.running) {
        uint8_t hdr_wire[USBDISP_IPC_HEADER_SIZE];
        if (have_first_hdr) {
            memcpy(hdr_wire, probe, 4U);
            if (recv_exact_poll(sock, hdr_wire + 4U, USBDISP_IPC_HEADER_SIZE - 4U,
                                fb, cur_win_w, cur_win_h) != 0) {
                break;
            }
            have_first_hdr = false;
        } else {
            if (recv_gud_header_coalesced(sock, hdr_wire, fb, cur_win_w, cur_win_h,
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
                present_framebuffer(g_state.window, fb, cur_win_w, cur_win_h, true);
                dl165_fb_reset_dirty(fb);
                has_pending_present = false;
                last_present_ms = monotonic_ms();
            }
        } else if (hdr.type == USBDISP_IPC_BLANK) {
            bool blanked = (hdr.flags & USBDISP_IPC_FLAG_BLANKED) != 0U;
            if (blanked && fb->pixels && fb->width > 0U && fb->height > 0U) {
                memset(fb->pixels, 0, (size_t)fb->width * (size_t)fb->height * sizeof(uint16_t));
            }
            fb->blanked = blanked;
            if (blanked) {
                present_framebuffer(g_state.window, fb, cur_win_w, cur_win_h, true);
                dl165_fb_reset_dirty(fb);
                has_pending_present = false;
                last_present_ms = monotonic_ms();
            }
        } else if (hdr.type == USBDISP_IPC_RECT) {
            if (hdr.payload_len > GUD_MAX_BUFFER_SIZE) {
                LOGE("GUD rect payload too large: %u", hdr.payload_len);
                break;
            }
            if (hdr.payload_len > 0U &&
                recv_exact_poll(sock, payload_buf, hdr.payload_len,
                                fb, cur_win_w, cur_win_h) != 0) {
                break;
            }
            bytes_this_sec += hdr.payload_len;
            bool is_lz4 = (hdr.flags & USBDISP_IPC_FLAG_LZ4) != 0U;
            if (gud_proto_apply_rect(fb, hdr.x, hdr.y, hdr.width, hdr.height,
                                     is_lz4, payload_buf, hdr.payload_len,
                                     lz4_scratch, GUD_MAX_BUFFER_SIZE) == 0) {
                fb->blanked = false;
                has_pending_present = true;
                uint64_t now = monotonic_ms();
                bool is_full_frame = (hdr.x == 0U && hdr.y == 0U &&
                                      hdr.width == fb->width && hdr.height == fb->height);
                if (is_full_frame || now - last_present_ms >= 16ULL) {
                    present_framebuffer(g_state.window, fb, cur_win_w, cur_win_h, is_full_frame);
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
                recv_exact_poll(sock, payload_buf, hdr.payload_len,
                                fb, cur_win_w, cur_win_h) != 0) {
                break;
            }
        }

        pthread_mutex_lock(&g_state.lock);
        bool need_redraw = g_state.redraw_requested;
        g_state.redraw_requested = false;
        pthread_mutex_unlock(&g_state.lock);
        if (need_redraw) {
            present_framebuffer(g_state.window, fb, cur_win_w, cur_win_h, true);
            if (has_pending_present) {
                dl165_fb_reset_dirty(fb);
                frames_this_sec++;
                has_pending_present = false;
            }
            last_present_ms = monotonic_ms();
        }

        update_gud_stats(&last_stat_ms, &frames_this_sec, &bytes_this_sec, fb);
    }

    free(lz4_scratch);
    free(payload_buf);
}

static void *receiver_thread_main(void *arg)
{
    (void)arg;
    (void)setpriority(PRIO_PROCESS, 0, -4); /* THREAD_PRIORITY_DISPLAY */
    LOGI("Receiver thread started (%s:%d)", g_state.host, g_state.port);

    const size_t pixel_cap = (size_t)DL165_MAX_WIDTH * (size_t)DL165_MAX_HEIGHT;
    uint16_t *pixel_mem = calloc(pixel_cap, sizeof(uint16_t));
    const size_t rx_cap = 64U * 1024U;
    uint8_t *rx_buf = malloc(rx_cap);

    if (!pixel_mem || !rx_buf) {
        LOGE("Failed to allocate framebuffer/rx memory");
        free(pixel_mem);
        free(rx_buf);
        set_status("Error: out of memory");
        return NULL;
    }

    dl165_fb_t fb;
    dl165_fb_init(&fb, pixel_mem, pixel_cap, 1280, 800);

    dl165_proto_t proto;
    dl165_proto_init(&proto, &fb, 1280, 800, 60);

    uint32_t cur_win_w = 0;
    uint32_t cur_win_h = 0;

    while (g_state.running) {
        char msg[160];
        snprintf(msg, sizeof(msg), "Waiting for DL-165 stream on %s:%d...",
                 g_state.host, g_state.port);
        set_status(msg);

        int sock = connect_tcp(g_state.host, g_state.port);
        if (sock < 0) {
            struct timespec ts = {0, 500 * 1000 * 1000}; /* retry every 500 ms */
            nanosleep(&ts, NULL);
            continue;
        }

        LOGI("Connected to stream at %s:%d!", g_state.host, g_state.port);
        set_status("Connected — waiting for first frame...");

        /* Auto-detect framed GUD1 vs raw DisplayLink 0xAF stream from first 4 bytes. */
        uint8_t probe[4];
        if (recv_exact_poll(sock, probe, 4U, &fb, &cur_win_w, &cur_win_h) != 0) {
            close(sock);
            continue;
        }
        if (probe[0] == 'G' && probe[1] == 'U' && probe[2] == 'D' && probe[3] == '1') {
            run_gud_session(sock, probe, &fb, &cur_win_w, &cur_win_h);
            close(sock);
            if (fb.pixels && fb.width > 0U && fb.height > 0U) {
                memset(fb.pixels, 0, (size_t)fb.width * (size_t)fb.height * sizeof(uint16_t));
            }
            fb.blanked = true;
            if (g_state.window) {
                present_framebuffer(g_state.window, &fb, &cur_win_w, &cur_win_h, true);
            }
            dl165_fb_reset_dirty(&fb);
            if (g_state.running) {
                struct timespec ts = {0, 500 * 1000 * 1000};
                nanosleep(&ts, NULL);
            }
            continue;
        }

        /* Not GUD1 — feed the 4 probed bytes straight into the DL-165 parser. */
        dl165_proto_feed_bulk(&proto, probe, 4U);

        uint64_t last_present_ms = monotonic_ms();
        uint64_t last_stat_ms = last_present_ms;
        uint32_t frames_this_sec = 0;
        uint64_t bytes_this_sec = 4;

        /*
         * Tear-free frame coalescing using `poll()`:
         *
         * DisplayLink streams a frame across multiple 32 KB USB chunks over
         * ~1-4 ms, followed by a quiet gap until the next frame. If we called
         * `present_framebuffer()` on the very first chunk of a frame, Android
         * would display a half-updated image (tearing partway down the screen).
         *
         * Instead:
         *   - While `fb.has_dirty` is false, wait up to 50 ms for data.
         *   - Once dirty pixels start arriving, keep draining chunks as long
         *     as more bytes arrive within 3 ms (coalescing the full frame).
         *   - Present the complete frame as soon as EITHER:
         *       1) `fb.dirty_y2 >= fb.height` (the bottom scanline arrived),
         *       2) 3 ms elapse with no further chunks (end of dirty burst), or
         *       3) 33 ms have elapsed since the last present (~30 fps floor).
         */
        struct pollfd pfd;
        pfd.fd = sock;
        pfd.events = POLLIN;

        while (g_state.running) {
            int timeout_ms = fb.has_dirty ? 3 : 50;
            int prc = poll(&pfd, 1, timeout_ms);
            if (prc < 0) {
                if (errno == EINTR) continue;
                LOGI("Stream poll error: %s", strerror(errno));
                break;
            }

            bool presented = false;
            if (prc == 0) {
                /* Quiet gap after a burst (or 50 ms idle): flush pending frame now. */
                if (fb.has_dirty) {
                    present_framebuffer(g_state.window, &fb, &cur_win_w, &cur_win_h, false);
                    dl165_fb_reset_dirty(&fb);
                    last_present_ms = monotonic_ms();
                    frames_this_sec++;
                    presented = true;
                }
            } else {
                ssize_t n = recv(sock, rx_buf, rx_cap, 0);
                if (n < 0) {
                    if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
                        continue;
                    }
                    LOGI("Stream recv error: %s", strerror(errno));
                    break;
                }
                if (n == 0) {
                    LOGI("Stream closed by host");
                    break;
                }

                bytes_this_sec += (uint64_t)n;
                dl165_proto_feed_bulk(&proto, rx_buf, (size_t)n);

                uint64_t now = monotonic_ms();
                bool hit_bottom = fb.has_dirty && (fb.dirty_y2 >= fb.height);
                bool overdue    = fb.has_dirty && (now - last_present_ms >= 33ULL);
                if (hit_bottom || overdue) {
                    present_framebuffer(g_state.window, &fb, &cur_win_w, &cur_win_h, false);
                    dl165_fb_reset_dirty(&fb);
                    last_present_ms = now;
                    frames_this_sec++;
                    presented = true;
                }
            }

            /* Re-present immediately on UI requests (contrast drag / screen rotation). */
            pthread_mutex_lock(&g_state.lock);
            bool need_redraw = g_state.redraw_requested;
            g_state.redraw_requested = false;
            pthread_mutex_unlock(&g_state.lock);
            if (need_redraw && !presented) {
                present_framebuffer(g_state.window, &fb, &cur_win_w, &cur_win_h, true);
                last_present_ms = monotonic_ms();
            }

            uint64_t now = monotonic_ms();
            if (now - last_stat_ms >= 1000ULL) {
                double mbps = (double)bytes_this_sec / (1024.0 * 1024.0);
                if (bytes_this_sec > 0U || frames_this_sec > 0U) {
                    LOGI("Stats: %ux%u blank=%d huff=%u base16=0x%x stride16=%u px=%llu unk=%llu fps=%u %.2f MiB/s",
                         fb.width, fb.height, fb.blanked ? 1 : 0,
                         proto.huff_entry_count, proto.base16_addr, proto.stride16_bytes,
                         (unsigned long long)proto.total_pixels_written,
                         (unsigned long long)proto.unknown_opcodes,
                         frames_this_sec, mbps);
                }
                if (fb.blanked) {
                    snprintf(msg, sizeof(msg), "Display off / standby — waiting for host...");
                } else {
                    snprintf(msg, sizeof(msg), "DL-165 LIVE • %ux%u • %u fps • %.2f MiB/s",
                             fb.width, fb.height, frames_this_sec, mbps);
                }
                set_status(msg);
                frames_this_sec = 0;
                bytes_this_sec = 0;
                last_stat_ms = now;
            }
        }

        close(sock);

        /* Clear the display to black when the stream closes (e.g. daemon stopped / USB ADB). */
        if (fb.pixels && fb.width > 0U && fb.height > 0U) {
            memset(fb.pixels, 0, (size_t)fb.width * (size_t)fb.height * sizeof(uint16_t));
        }
        fb.blanked = true;
        if (g_state.window) {
            present_framebuffer(g_state.window, &fb, &cur_win_w, &cur_win_h, true);
        }
        dl165_fb_reset_dirty(&fb);

        /* Pause briefly before reconnecting so we don't spin while host is idle. */
        if (g_state.running) {
            struct timespec ts = {0, 500 * 1000 * 1000};
            nanosleep(&ts, NULL);
        }
    }

    dl165_proto_destroy(&proto);
    free(rx_buf);
    free(pixel_mem);
    LOGI("Receiver thread stopped.");
    return NULL;
}

JNIEXPORT void JNICALL
Java_com_firehd10_dl165_MainActivity_nativeStart(JNIEnv *env, jobject thiz,
                                                 jobject surface, jstring host_j, jint port)
{
    (void)thiz;

    /* Stop any previous session cleanly before starting a new one. */
    if (g_state.thread_started) {
        g_state.running = false;
        pthread_join(g_state.thread, NULL);
        g_state.thread_started = false;
    }
    if (g_state.window) {
        ANativeWindow_release(g_state.window);
        g_state.window = NULL;
    }

    g_state.window = ANativeWindow_fromSurface(env, surface);
    if (!g_state.window) {
        LOGE("ANativeWindow_fromSurface returned NULL");
        return;
    }

    const char *host_utf = (*env)->GetStringUTFChars(env, host_j, NULL);
    snprintf(g_state.host, sizeof(g_state.host), "%s", host_utf ? host_utf : "127.0.0.1");
    if (host_utf) {
        (*env)->ReleaseStringUTFChars(env, host_j, host_utf);
    }
    g_state.port = (int)port;

    g_state.running = true;
    if (pthread_create(&g_state.thread, NULL, receiver_thread_main, NULL) == 0) {
        g_state.thread_started = true;
    } else {
        LOGE("pthread_create failed");
        g_state.running = false;
    }
}

JNIEXPORT void JNICALL
Java_com_firehd10_dl165_MainActivity_nativeStop(JNIEnv *env, jobject thiz)
{
    (void)env;
    (void)thiz;

    if (g_state.thread_started) {
        g_state.running = false;
        pthread_join(g_state.thread, NULL);
        g_state.thread_started = false;
    }
    if (g_state.window) {
        ANativeWindow_release(g_state.window);
        g_state.window = NULL;
    }
}

JNIEXPORT void JNICALL
Java_com_firehd10_dl165_MainActivity_nativeSetContrast(JNIEnv *env, jobject thiz, jint percent)
{
    (void)env;
    (void)thiz;

    int clamped = (int)percent;
    if (clamped < 50) clamped = 50;
    if (clamped > 200) clamped = 200;

    pthread_mutex_lock(&g_state.lock);
    if (clamped != g_state.contrast_percent) {
        rebuild_contrast_lut(clamped);
        g_state.contrast_percent = clamped;
    }
    g_state.redraw_requested = true;
    pthread_mutex_unlock(&g_state.lock);
}

JNIEXPORT void JNICALL
Java_com_firehd10_dl165_MainActivity_nativeRequestRedraw(JNIEnv *env, jobject thiz)
{
    (void)env;
    (void)thiz;

    pthread_mutex_lock(&g_state.lock);
    g_state.redraw_requested = true;
    pthread_mutex_unlock(&g_state.lock);
}

JNIEXPORT jstring JNICALL
Java_com_firehd10_dl165_MainActivity_nativeGetStatus(JNIEnv *env, jobject thiz)
{
    (void)thiz;
    char copy[160];
    pthread_mutex_lock(&g_state.lock);
    snprintf(copy, sizeof(copy), "%s", g_state.status_text);
    pthread_mutex_unlock(&g_state.lock);
    return (*env)->NewStringUTF(env, copy);
}
