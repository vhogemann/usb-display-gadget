/*
 * backend_dl165.c — DisplayLink DL-165 (`udl`) EP0 & EP1 runtime backend.
 *
 * Owns `dl165_proto_t`, the 32 KB EP1 bulk reader thread (with Huffman table
 * caching for late-joining Android clients and redundant-decode bypass on
 * Android), EP0 control request dispatch, and disconnect/enable hooks.
 */

#define _POSIX_C_SOURCE 200809L

#include "backend_dl165.h"

#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <time.h>
#include <unistd.h>

#include "dl165_proto.h"
#include "ffs_usb.h"
#include "shm_fb.h"

typedef struct {
    daemon_backend_t base;
    daemon_env_t     env;
    dl165_proto_t    proto;
    pthread_mutex_t  ep1_lock;
    int              ep1_fd;
    pthread_t        ep1_tid;
    bool             ep1_started;
} dl165_backend_t;

static inline bool is_running(const dl165_backend_t *be)
{
    return !be->env.running || (*be->env.running != 0);
}

/*
 * EP1 Bulk OUT Reader Thread (DL-165 mode):
 * Continuously reads 32 KB chunks sent by Linux `udl` (`udl_submit_urb`) or
 * Windows DisplayLink and decodes them into the shared RGB565 framebuffer
 * (and optionally forwards the raw `0xAF` stream over TCP to Android).
 *
 * Why 32 KB instead of 64 KB?
 * On MediaTek MT8173 (`musb-mtu3d`), the USB QMU DMA descriptor stores the
 * RX buffer length in a 16-bit field (`0..65535`). Passing 65536 (`0x10000`)
 * overflows to 0 and triggers `[MU3D][Q]RX EP1 Recv Length error`. Using 32 KB
 * (`DL165_EP1_CHUNK_SIZE`, exact multiple of 512 B) cuts syscall overhead in
 * half while staying well under the 65,535 B hardware limit.
 */
static void *ep1_reader_thread(void *arg)
{
    dl165_backend_t *be = (dl165_backend_t *)arg;
    (void)setpriority(PRIO_PROCESS, 0, -8);

    const size_t buf_size = DL165_EP1_CHUNK_SIZE;
    uint8_t *buf = malloc(buf_size);
    if (!buf) {
        fprintf(stderr, "[dl165d] Out of memory allocating EP1 buffer\n");
        return NULL;
    }

    fprintf(stderr, "[dl165d] EP1 bulk reader thread started (buf=%zu bytes).\n", buf_size);
    bool logged_first_rx = false;
    uint32_t verbose_pkts_logged = 0U;
    uint64_t prev_unknown = 0U;

    while (is_running(be)) {
        tcp_bridge_poll_accept(be->env.bridge, be->env.fb);

        pthread_mutex_lock(&be->ep1_lock);
        int fd = be->ep1_fd;
        pthread_mutex_unlock(&be->ep1_lock);

        if (fd < 0) {
            struct timespec ts = {0, 20 * 1000 * 1000};
            nanosleep(&ts, NULL);
            ffs_reopen_ep1(&be->ep1_fd, be->env.ep1_path, &be->ep1_lock, be->env.running);
            continue;
        }
        ssize_t n = read(fd, buf, buf_size);
        if (n < 0) {
            int err = errno;
            if (err == EINTR || err == EAGAIN || err == ESHUTDOWN || err == ENODEV) {
                /*
                 * ESHUTDOWN / ENODEV happen normally when the USB cable is
                 * unplugged or suspended; reopen `ep1` to clear sticky
                 * `epfile->error` so replugging resumes cleanly without spam.
                 */
                struct timespec ts = {0, 20 * 1000 * 1000}; /* 20 ms */
                nanosleep(&ts, NULL);
                if (err == ESHUTDOWN || err == ENODEV) {
                    ffs_reopen_ep1(&be->ep1_fd, be->env.ep1_path, &be->ep1_lock, be->env.running);
                }
                continue;
            }
            fprintf(stderr, "[dl165d] EP1 read error: %s\n", strerror(err));
            break;
        }
        if (n == 0) {
            continue;
        }
        if (!logged_first_rx) {
            fprintf(stderr, "[dl165d] First EP1 bulk packet received (%zd bytes)!\n", n);
            logged_first_rx = true;
        }

        /* Cache `0xAF 0xE0` Huffman table packets for late-joining Android clients. */
        bool is_huff_pkt = ((size_t)n >= 2U && buf[0] == DL165_MSG_BULK &&
                            buf[1] == DL165_CMD_HUFFMAN_TABLE);
        if (is_huff_pkt) {
            tcp_bridge_cache_huff(be->env.bridge, buf, (size_t)n);
        }

        /* In verbose mode, hex-dump the first 32 bytes of the first 20 EP1 packets. */
        if (be->env.verbose && verbose_pkts_logged < 20U) {
            size_t dump_n = ((size_t)n < 32U) ? (size_t)n : 32U;
            fprintf(stderr, "[dl165d] EP1 pkt #%u (%zd B): ", verbose_pkts_logged + 1U, n);
            for (size_t i = 0U; i < dump_n; i++) {
                fprintf(stderr, "%02x", buf[i]);
            }
            fprintf(stderr, "%s\n", ((size_t)n > dump_n) ? "..." : "");
            verbose_pkts_logged++;
        }

        /* Accept a newly connecting Android client before forwarding bytes. */
        tcp_bridge_poll_accept(be->env.bridge, be->env.fb);

#ifdef __ANDROID__
        /*
         * On Android, `com.firehd10.dl165` decodes the raw `0xAF` stream itself
         * directly into an `ANativeWindow` Surface. Skip redundant pixel
         * decoding in `dl165d` while the app is connected, except for tiny
         * control/modeset chunks (<= 256 bytes) and Huffman table uploads so
         * we still track width/height/table state for reconnects.
         */
        uint32_t prev_w = be->env.fb->width;
        uint32_t prev_h = be->env.fb->height;
        bool prev_blank = be->env.fb->blanked;
        uint32_t prev_base16 = be->proto.base16_addr;
        uint32_t prev_stride16 = be->proto.stride16_bytes;
        uint8_t prev_depth = be->proto.regs[DL165_REG_COLORDEPTH];
        if (!tcp_bridge_has_client(be->env.bridge) || (size_t)n <= 256U || is_huff_pkt) {
            dl165_proto_feed_bulk(&be->proto, buf, (size_t)n);
        }
        if (be->env.verbose &&
            (be->env.fb->width != prev_w || be->env.fb->height != prev_h ||
             be->env.fb->blanked != prev_blank ||
             be->proto.base16_addr != prev_base16 ||
             be->proto.stride16_bytes != prev_stride16 ||
             be->proto.regs[DL165_REG_COLORDEPTH] != prev_depth)) {
            fprintf(stderr, "[dl165d] Regs: %ux%u blank=%d base16=0x%06x stride16=%u depth=0x%02x\n",
                    be->env.fb->width, be->env.fb->height, be->env.fb->blanked ? 1 : 0,
                    be->proto.base16_addr, be->proto.stride16_bytes,
                    be->proto.regs[DL165_REG_COLORDEPTH]);
        }
#else
        dl165_proto_feed_bulk(&be->proto, buf, (size_t)n);
        if (be->env.fb->has_dirty) {
            daemon_shm_publish(be->env.shm, be->env.fb);
        }
#endif

        if (be->env.verbose && be->proto.unknown_opcodes > prev_unknown &&
            be->proto.unknown_opcodes <= 32U) {
            size_t dump_n = ((size_t)n < 32U) ? (size_t)n : 32U;
            fprintf(stderr, "[dl165d] Unknown opcode in pkt (%zd B): ", n);
            for (size_t i = 0U; i < dump_n; i++) {
                fprintf(stderr, "%02x", buf[i]);
            }
            fprintf(stderr, "%s\n", ((size_t)n > dump_n) ? "..." : "");
            prev_unknown = be->proto.unknown_opcodes;
        }

        /* Forward the exact raw DisplayLink bytes to the Android bridge if attached. */
        tcp_bridge_send_all(be->env.bridge, buf, (size_t)n);
    }

    free(buf);
    fprintf(stderr, "[dl165d] EP1 bulk reader thread exiting.\n");
    return NULL;
}

static int dl165_start(daemon_backend_t *self)
{
    dl165_backend_t *be = (dl165_backend_t *)self;
    if (pthread_create(&be->ep1_tid, NULL, ep1_reader_thread, be) != 0) {
        perror("[dl165d] pthread_create");
        return -1;
    }
    be->ep1_started = true;
    return 0;
}

static void dl165_on_setup(daemon_backend_t *self, const struct usb_ctrlrequest *req)
{
    dl165_backend_t *be = (dl165_backend_t *)self;
    uint16_t wValue  = FFS_CPU_TO_LE16(req->wValue);
    uint16_t wIndex  = FFS_CPU_TO_LE16(req->wIndex);
    uint16_t wLength = FFS_CPU_TO_LE16(req->wLength);
    bool is_in = (req->bRequestType & USB_DIR_IN) != 0;

    uint8_t reply[4096];
    int rc = dl165_proto_handle_ep0(&be->proto,
                                    req->bRequestType,
                                    req->bRequest,
                                    wValue, wIndex, wLength,
                                    reply, sizeof(reply));

    /* In verbose mode, log every EP0 request except repetitive 1-byte EDID reads. */
    bool log_ep0 = be->env.verbose &&
                   !(req->bRequest == DL165_USB_REQ_EDID_READ &&
                     wLength == 2U && wValue != 0U);

    if (rc < 0) {
        fprintf(stderr, "[dl165d] Stalling unknown EP0 req: type=0x%02x req=0x%02x val=0x%04x idx=0x%04x len=%u\n",
                req->bRequestType, req->bRequest, wValue, wIndex, wLength);
        /* FunctionFS convention: opposite-direction 0-byte transfer stalls EP0. */
        if (is_in) {
            (void)read(be->env.ep0_fd, reply, 0);
        } else {
            (void)write(be->env.ep0_fd, reply, 0);
        }
        return;
    }

    if (is_in) {
        if (log_ep0) {
            fprintf(stderr, "[dl165d] EP0 IN:  type=0x%02x req=0x%02x val=0x%04x idx=0x%04x len=%u -> %d B\n",
                    req->bRequestType, req->bRequest, wValue, wIndex, wLength, rc);
        }
        if (write(be->env.ep0_fd, reply, (size_t)rc) < 0) {
            perror("[dl165d] EP0 IN write");
        }
        return;
    }

    /* OUT request (e.g. channel select 0x12, RAM write 0x03). */
    size_t to_read = (wLength < sizeof(reply)) ? wLength : sizeof(reply);
    ssize_t got = read(be->env.ep0_fd, reply, to_read);
    if (got < 0) {
        perror("[dl165d] EP0 OUT read");
        return;
    }

    if (log_ep0) {
        fprintf(stderr, "[dl165d] EP0 OUT: type=0x%02x req=0x%02x val=0x%04x idx=0x%04x len=%u (got=%zd B)",
                req->bRequestType, req->bRequest, wValue, wIndex, wLength, got);
        size_t dump_n = ((size_t)got < 32U) ? (size_t)got : 32U;
        if (dump_n > 0U) {
            fprintf(stderr, " data=");
            for (size_t i = 0U; i < dump_n; i++) {
                fprintf(stderr, "%02x", reply[i]);
            }
            if ((size_t)got > dump_n) {
                fprintf(stderr, "...");
            }
        }
        fprintf(stderr, "\n");
    }
    dl165_proto_handle_ep0_out_data(&be->proto,
                                    req->bRequest,
                                    wValue, wIndex,
                                    reply, (size_t)got);
}

static void dl165_on_enable(daemon_backend_t *self)
{
    dl165_backend_t *be = (dl165_backend_t *)self;
    be->env.fb->blanked = false;
    daemon_shm_publish(be->env.shm, be->env.fb);
    tcp_bridge_send_blank(be->env.bridge, false);
}

static void dl165_on_disconnect(daemon_backend_t *self)
{
    dl165_backend_t *be = (dl165_backend_t *)self;
    daemon_shm_clear_and_blank(be->env.shm, be->env.fb);
    tcp_bridge_send_blank(be->env.bridge, true);
}

static void dl165_notify_shutdown(daemon_backend_t *self)
{
    (void)self;
}

static void dl165_stop_and_destroy(daemon_backend_t *self)
{
    dl165_backend_t *be = (dl165_backend_t *)self;

    /* Closing ep1_fd wakes the reader thread cleanly (portable to Android bionic). */
    pthread_mutex_lock(&be->ep1_lock);
    int cur_ep1_fd = be->ep1_fd;
    be->ep1_fd = -1;
    pthread_mutex_unlock(&be->ep1_lock);
    if (cur_ep1_fd >= 0) {
        close(cur_ep1_fd);
    }
    if (be->ep1_started) {
        pthread_join(be->ep1_tid, NULL);
    }

    dl165_proto_destroy(&be->proto);
    fprintf(stderr, "[dl165d] Shutdown complete. Bulk bytes=%llu cmds=%llu pixels=%llu unknown=%llu\n",
            (unsigned long long)be->proto.total_bulk_bytes,
            (unsigned long long)be->proto.total_commands,
            (unsigned long long)be->proto.total_pixels_written,
            (unsigned long long)be->proto.unknown_opcodes);
    pthread_mutex_destroy(&be->ep1_lock);
    free(be);
}

static const daemon_backend_ops_t g_dl165_ops = {
    .start            = dl165_start,
    .on_setup         = dl165_on_setup,
    .on_enable        = dl165_on_enable,
    .on_disconnect    = dl165_on_disconnect,
    .notify_shutdown  = dl165_notify_shutdown,
    .stop_and_destroy = dl165_stop_and_destroy,
};

daemon_backend_t *daemon_backend_dl165_create(const daemon_env_t *env)
{
    dl165_backend_t *be = calloc(1U, sizeof(*be));
    if (!be) {
        return NULL;
    }
    be->base.ops = &g_dl165_ops;
    be->env = *env;
    be->ep1_fd = env->ep1_fd;
    pthread_mutex_init(&be->ep1_lock, NULL);
    dl165_proto_init(&be->proto, env->fb, env->width, env->height, 60);
    return &be->base;
}
