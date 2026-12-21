/*
 * backend_gud.c — Generic USB Display (GUD, 1d50:614d) EP0 & EP1 runtime backend.
 *
 * Owns `gud_proto_t`, the active `GUD_REQ_SET_BUFFER` transfer handoff state
 * and its synchronization primitives (`gud_lock`, `gud_cond`, `gud_done_cond`),
 * the zero-copy 512-byte-aligned EP1 reader thread, and EP0 IN/OUT handlers.
 */

#define _POSIX_C_SOURCE 200809L

#include "backend_gud.h"

#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <time.h>
#include <unistd.h>

#include "ffs_usb.h"
#include "gud_proto.h"
#include "shm_fb.h"

/* Active GUD bulk transfer state armed by EP0 `GUD_REQ_SET_BUFFER`. */
typedef struct {
    bool     active;
    uint64_t seq;
    uint32_t x;
    uint32_t y;
    uint32_t width;
    uint32_t height;
    uint32_t uncompressed_len;
    uint32_t expected_wire_len;
    uint32_t received_len;
    uint8_t  compression;
} gud_xfer_state_t;

typedef struct {
    daemon_backend_t base;
    daemon_env_t     env;
    gud_proto_t      proto;
    pthread_mutex_t  lock;
    pthread_cond_t   xfer_ready_cond;
    pthread_cond_t   xfer_done_cond;
    gud_xfer_state_t xfer;
    int              ep1_fd;
    pthread_t        ep1_tid;
    bool             ep1_started;
} gud_backend_t;

static inline bool is_running(const gud_backend_t *be)
{
    return !be->env.running || (*be->env.running != 0);
}

static struct timespec realtime_deadline_ms(long delta_ms)
{
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec  += delta_ms / 1000L;
    ts.tv_nsec += (delta_ms % 1000L) * 1000000L;
    if (ts.tv_nsec >= 1000000000L) {
        ts.tv_sec += 1;
        ts.tv_nsec -= 1000000000L;
    }
    return ts;
}

/*
 * EP1 Bulk OUT Reader Thread (GUD mode):
 * Waits for `GUD_REQ_SET_BUFFER` to arm a transfer, reads zero-copy straight
 * into `xfer_buf` in <= 32 KB, 512-byte-aligned chunks, applies locally on
 * desktop Linux, and forwards the framed `"GUD1"` packet over TCP to Android.
 *
 * Sizing the final read to `round_up_512(remaining)` avoids a classic
 * FunctionFS hang: Linux `gud.ko` calls `usb_bulk_msg()` without
 * `URB_ZERO_PACKET`, so a larger read would block forever whenever the
 * transfer length is an exact multiple of 512 bytes.
 */
static void *ep1_gud_reader_thread(void *arg)
{
    gud_backend_t *be = (gud_backend_t *)arg;
    (void)setpriority(PRIO_PROCESS, 0, -8);

    /* Extra 512 B headroom allows direct 512-byte-aligned final USB read. */
    uint8_t *xfer_buf = malloc(GUD_MAX_BUFFER_SIZE + 512U);
#ifndef __ANDROID__
    uint8_t *lz4_scratch = malloc(GUD_MAX_BUFFER_SIZE);
#else
    uint8_t *lz4_scratch = NULL;
#endif
    if (!xfer_buf
#ifndef __ANDROID__
        || !lz4_scratch
#endif
    ) {
        fprintf(stderr, "[dl165d] Out of memory allocating GUD buffers\n");
        free(xfer_buf);
        free(lz4_scratch);
        return NULL;
    }

    fprintf(stderr, "[dl165d] GUD EP1 bulk reader thread started (chunk=%u bytes).\n",
            DL165_EP1_CHUNK_SIZE);
    bool logged_first_rx = false;

    while (is_running(be)) {
        pthread_mutex_lock(&be->lock);
        while (is_running(be) && !be->xfer.active) {
            struct timespec ts = realtime_deadline_ms(50L);
            (void)pthread_cond_timedwait(&be->xfer_ready_cond, &be->lock, &ts);
            if (!be->xfer.active) {
                dl165_fb_t fb_snap = *be->env.fb;
                pthread_mutex_unlock(&be->lock);
                tcp_bridge_poll_accept(be->env.bridge, &fb_snap);
                pthread_mutex_lock(&be->lock);
            }
        }
        if (!is_running(be)) {
            pthread_mutex_unlock(&be->lock);
            break;
        }
        gud_xfer_state_t xfer = be->xfer;
        pthread_mutex_unlock(&be->lock);

        if (xfer.expected_wire_len == 0U || xfer.expected_wire_len > GUD_MAX_BUFFER_SIZE) {
            pthread_mutex_lock(&be->lock);
            if (be->xfer.seq == xfer.seq) {
                be->xfer.active = false;
                pthread_cond_signal(&be->xfer_done_cond);
            }
            pthread_mutex_unlock(&be->lock);
            continue;
        }

        uint32_t received = xfer.received_len;
        bool aborted = false;
        while (is_running(be) && received < xfer.expected_wire_len) {
            uint32_t rem = xfer.expected_wire_len - received;
            size_t req_len = (rem >= DL165_EP1_CHUNK_SIZE)
                ? DL165_EP1_CHUNK_SIZE
                : (((size_t)rem + 511U) & ~511U);
            if (req_len == 0U) {
                req_len = 512U;
            }

            pthread_mutex_lock(&be->lock);
            int fd = be->ep1_fd;
            pthread_mutex_unlock(&be->lock);

            if (fd < 0) {
                struct timespec ts = {0, 20 * 1000 * 1000};
                nanosleep(&ts, NULL);
                ffs_reopen_ep1(&be->ep1_fd, be->env.ep1_path, &be->lock, be->env.running);
                pthread_mutex_lock(&be->lock);
                bool still_mine = be->xfer.active && (be->xfer.seq == xfer.seq);
                pthread_mutex_unlock(&be->lock);
                if (!still_mine) {
                    aborted = true;
                    break;
                }
                continue;
            }

            ssize_t n = read(fd, xfer_buf + received, req_len);
            if (n < 0) {
                int err = errno;
                if (err == EINTR || err == EAGAIN || err == ESHUTDOWN || err == ENODEV) {
                    struct timespec ts = {0, 20 * 1000 * 1000};
                    nanosleep(&ts, NULL);
                    if (err == ESHUTDOWN || err == ENODEV) {
                        ffs_reopen_ep1(&be->ep1_fd, be->env.ep1_path, &be->lock, be->env.running);
                    }
                    pthread_mutex_lock(&be->lock);
                    bool still_mine = be->xfer.active && (be->xfer.seq == xfer.seq);
                    pthread_mutex_unlock(&be->lock);
                    if (!still_mine) {
                        aborted = true;
                        break;
                    }
                    continue;
                }
                fprintf(stderr, "[dl165d] GUD EP1 read error: %s\n", strerror(err));
                aborted = true;
                break;
            }
            if (n == 0) {
                continue;
            }
            size_t copy_n = (size_t)n;
            if (copy_n > rem) {
                copy_n = rem;
            }
            received += (uint32_t)copy_n;
            if (!logged_first_rx) {
                fprintf(stderr, "[dl165d] First GUD EP1 bulk chunk received (%zd bytes)!\n", n);
                logged_first_rx = true;
            }

            /*
             * Short-packet boundary guard: if a High-Speed USB bulk read ends
             * with a non-512-byte packet before `expected_wire_len`, the host
             * ended this transfer early. Abort immediately so we never read
             * into the next transfer and desync the LZ4 stream.
             */
            if (received < xfer.expected_wire_len && ((size_t)n % 512U) != 0U) {
                fprintf(stderr,
                        "[dl165d] GUD EP1 short transfer: got %u/%u bytes (last chunk=%zd) — aborting rect\n",
                        received, xfer.expected_wire_len, n);
                aborted = true;
                break;
            }

            /* Bail out cleanly if EP0 cancelled or superseded this transfer. */
            pthread_mutex_lock(&be->lock);
            bool still_mine = be->xfer.active && (be->xfer.seq == xfer.seq);
            if (still_mine) {
                be->xfer.received_len = received;
            }
            pthread_mutex_unlock(&be->lock);
            if (!still_mine) {
                aborted = true;
                break;
            }
        }

        if (aborted || !is_running(be) || received < xfer.expected_wire_len) {
            pthread_mutex_lock(&be->lock);
            if (be->xfer.seq == xfer.seq) {
                be->xfer.active = false;
                pthread_cond_signal(&be->xfer_done_cond);
            }
            pthread_mutex_unlock(&be->lock);
            continue;
        }

        bool is_lz4 = (xfer.compression == GUD_COMPRESSION_LZ4);
        bool send_ok = false;

        pthread_mutex_lock(&be->lock);
        if (be->xfer.seq == xfer.seq) {
            be->xfer.active = false;
            pthread_cond_signal(&be->xfer_done_cond);
            be->proto.total_bulk_bytes += (uint64_t)xfer.expected_wire_len;
            be->proto.total_rects++;
            if (is_lz4) {
                be->proto.total_lz4_rects++;
            }
#ifndef __ANDROID__
            if (gud_proto_apply_rect(be->env.fb, xfer.x, xfer.y, xfer.width, xfer.height,
                                     is_lz4, xfer_buf, xfer.expected_wire_len,
                                     lz4_scratch, GUD_MAX_BUFFER_SIZE) == 0) {
                be->env.fb->blanked = false;
                daemon_shm_publish(be->env.shm, be->env.fb);
            } else {
                fprintf(stderr, "[dl165d] Failed to apply GUD rect (%u,%u %ux%u lz4=%d len=%u)\n",
                        xfer.x, xfer.y, xfer.width, xfer.height,
                        is_lz4 ? 1 : 0, xfer.expected_wire_len);
            }
#endif
            send_ok = true;
        }
        dl165_fb_t fb_snap = *be->env.fb;
        pthread_mutex_unlock(&be->lock);

        if (send_ok) {
            tcp_bridge_poll_accept(be->env.bridge, &fb_snap);
            tcp_bridge_send_gud_rect(be->env.bridge, xfer.x, xfer.y, xfer.width, xfer.height,
                                     is_lz4, xfer_buf, xfer.expected_wire_len);
        }
    }

    free(lz4_scratch);
    free(xfer_buf);
    fprintf(stderr, "[dl165d] GUD EP1 bulk reader thread exiting.\n");
    return NULL;
}

static int gud_start(daemon_backend_t *self)
{
    gud_backend_t *be = (gud_backend_t *)self;
    if (pthread_create(&be->ep1_tid, NULL, ep1_gud_reader_thread, be) != 0) {
        perror("[dl165d] pthread_create");
        return -1;
    }
    be->ep1_started = true;
    return 0;
}

static void gud_on_setup(daemon_backend_t *self, const struct usb_ctrlrequest *req)
{
    gud_backend_t *be = (gud_backend_t *)self;
    uint16_t wValue  = FFS_CPU_TO_LE16(req->wValue);
    uint16_t wIndex  = FFS_CPU_TO_LE16(req->wIndex);
    uint16_t wLength = FFS_CPU_TO_LE16(req->wLength);
    bool is_in = (req->bRequestType & USB_DIR_IN) != 0;

    /* 4 KB buffer covers GUD GET_CONNECTOR_MODES (3072 B) and EDID (2048 B). */
    uint8_t reply[4096];

    if (is_in) {
        pthread_mutex_lock(&be->lock);
        int rc = gud_proto_handle_ep0_in(&be->proto,
                                         req->bRequestType,
                                         req->bRequest,
                                         wValue, wIndex, wLength,
                                         reply, sizeof(reply));
        pthread_mutex_unlock(&be->lock);
        if (rc < 0) {
            fprintf(stderr, "[dl165d] GUD stall EP0 IN: type=0x%02x req=0x%02x val=0x%04x idx=0x%04x len=%u\n",
                    req->bRequestType, req->bRequest, wValue, wIndex, wLength);
            (void)read(be->env.ep0_fd, reply, 0);
        } else {
            if (be->env.verbose && req->bRequest != GUD_REQ_GET_STATUS) {
                fprintf(stderr, "[dl165d] GUD EP0 IN:  req=0x%02x val=0x%04x len=%u -> %d B\n",
                        req->bRequest, wValue, wLength, rc);
            }
            if (write(be->env.ep0_fd, reply, (size_t)rc) < 0) {
                perror("[dl165d] GUD EP0 IN write");
            }
        }
        return;
    }

    size_t to_read = (wLength < sizeof(reply)) ? wLength : sizeof(reply);
    ssize_t got = read(be->env.ep0_fd, reply, to_read);
    if (got < 0) {
        perror("[dl165d] GUD EP0 OUT read");
        return;
    }

    pthread_mutex_lock(&be->lock);
    int evt = gud_proto_handle_ep0_out(&be->proto,
                                       req->bRequestType,
                                       req->bRequest,
                                       wValue, wIndex,
                                       reply, (size_t)got);
    bool do_mode = false;
    bool do_blank = false;
    uint32_t mw = be->env.fb->width;
    uint32_t mh = be->env.fb->height;
    bool is_blank = be->env.fb->blanked;

    if (evt == GUD_EVT_BUFFER_ARMED) {
        /*
         * Wait briefly for the previous transfer to finish reading from EP1
         * so back-to-back SET_BUFFER requests never clobber `be->xfer` and
         * trigger a 3-second host timeout (-110).
         */
        if (be->xfer.active) {
            struct timespec ts = realtime_deadline_ms(500L);
            while (is_running(be) && be->xfer.active) {
                if (pthread_cond_timedwait(&be->xfer_done_cond, &be->lock, &ts) == ETIMEDOUT) {
                    break;
                }
            }
        }
        be->xfer.seq++;
        be->xfer.x = be->proto.pending_buf.x;
        be->xfer.y = be->proto.pending_buf.y;
        be->xfer.width = be->proto.pending_buf.width;
        be->xfer.height = be->proto.pending_buf.height;
        be->xfer.uncompressed_len = be->proto.pending_buf.length;
        be->xfer.expected_wire_len = be->proto.pending_buf.wire_length;
        be->xfer.received_len = 0U;
        be->xfer.compression = be->proto.pending_buf.compression;
        be->xfer.active = true;
        pthread_cond_signal(&be->xfer_ready_cond);
    } else if (evt == GUD_EVT_MODE_CHANGED) {
        daemon_shm_publish(be->env.shm, be->env.fb);
        mw = be->env.fb->width;
        mh = be->env.fb->height;
        do_mode = true;
    } else if (evt == GUD_EVT_BLANK_CHANGED) {
        daemon_shm_publish(be->env.shm, be->env.fb);
        is_blank = be->env.fb->blanked;
        do_blank = true;
    }
    pthread_mutex_unlock(&be->lock);

    if (be->env.verbose && req->bRequest != GUD_REQ_SET_BUFFER) {
        fprintf(stderr, "[dl165d] GUD EP0 OUT: req=0x%02x val=0x%04x len=%u (got=%zd B) evt=%d\n",
                req->bRequest, wValue, wLength, got, evt);
    }
    if (do_mode) {
        tcp_bridge_send_gud_mode(be->env.bridge, mw, mh);
    }
    if (do_blank) {
        tcp_bridge_send_gud_blank(be->env.bridge, is_blank);
    }
}

static void gud_on_disconnect(daemon_backend_t *self)
{
    gud_backend_t *be = (gud_backend_t *)self;
    pthread_mutex_lock(&be->lock);
    be->xfer.seq++;
    be->xfer.active = false;
    pthread_cond_broadcast(&be->xfer_done_cond);
    daemon_shm_clear_and_blank(be->env.shm, be->env.fb);
    pthread_mutex_unlock(&be->lock);
    tcp_bridge_send_gud_blank(be->env.bridge, true);
}

static void gud_notify_shutdown(daemon_backend_t *self)
{
    gud_backend_t *be = (gud_backend_t *)self;
    pthread_mutex_lock(&be->lock);
    be->xfer.seq++;
    be->xfer.active = false;
    pthread_cond_broadcast(&be->xfer_ready_cond);
    pthread_cond_broadcast(&be->xfer_done_cond);
    pthread_mutex_unlock(&be->lock);
}

static void gud_stop_and_destroy(daemon_backend_t *self)
{
    gud_backend_t *be = (gud_backend_t *)self;

    /* Closing ep1_fd wakes the reader thread cleanly (portable to Android bionic). */
    pthread_mutex_lock(&be->lock);
    int cur_ep1_fd = be->ep1_fd;
    be->ep1_fd = -1;
    pthread_mutex_unlock(&be->lock);
    if (cur_ep1_fd >= 0) {
        close(cur_ep1_fd);
    }
    if (be->ep1_started) {
        pthread_join(be->ep1_tid, NULL);
    }

    fprintf(stderr, "[dl165d] Shutdown complete (GUD). Bulk bytes=%llu rects=%llu lz4_rects=%llu ep0_reqs=%llu\n",
            (unsigned long long)be->proto.total_bulk_bytes,
            (unsigned long long)be->proto.total_rects,
            (unsigned long long)be->proto.total_lz4_rects,
            (unsigned long long)be->proto.total_ep0_reqs);

    pthread_cond_destroy(&be->xfer_ready_cond);
    pthread_cond_destroy(&be->xfer_done_cond);
    pthread_mutex_destroy(&be->lock);
    free(be);
}

static const daemon_backend_ops_t g_gud_ops = {
    .start            = gud_start,
    .on_setup         = gud_on_setup,
    .on_enable        = NULL,
    .on_disconnect    = gud_on_disconnect,
    .notify_shutdown  = gud_notify_shutdown,
    .stop_and_destroy = gud_stop_and_destroy,
};

daemon_backend_t *daemon_backend_gud_create(const daemon_env_t *env)
{
    gud_backend_t *be = calloc(1U, sizeof(*be));
    if (!be) {
        return NULL;
    }
    be->base.ops = &g_gud_ops;
    be->env = *env;
    be->ep1_fd = env->ep1_fd;
    pthread_mutex_init(&be->lock, NULL);
    pthread_cond_init(&be->xfer_ready_cond, NULL);
    pthread_cond_init(&be->xfer_done_cond, NULL);
    gud_proto_init(&be->proto, env->fb, env->width, env->height, 60);
    return &be->base;
}
