/*
 * dl165d.c — Userspace DisplayLink DL-165 (`udl`) USB FunctionFS Gadget Daemon.
 *
 * What this daemon does:
 *   1. Creates a POSIX shared-memory framebuffer (`/dl165_fb`) that viewer apps
 *      (like `dl165-preview` on Fedora) map read-only to display live pixels.
 *   2. Opens Linux USB FunctionFS (`/dev/usb-ffs/dl165/ep0`) and registers our
 *      DisplayLink USB interface descriptor (1 Bulk OUT endpoint: EP 1 OUT).
 *   3. Binds the gadget to the USB Device Controller (e.g. `dummy_udc.0` on
 *      Fedora or the Fire HD 10's hardware UDC in Phase 4).
 *   4. Runs two threads:
 *        - EP0 control thread: answers host setup packets (EDID, channel 0x12,
 *          vendor firmware descriptor 0x5F) and handles USB bind/enable events.
 *        - EP1 bulk reader thread: reads 64 KB chunks of `0xAF` DisplayLink
 *          commands from the host and feeds them into `dl165_proto_feed_bulk()`.
 *
 * Usage:
 *   dl165d --demo                                # Animated RGB565 test pattern
 *   dl165d --ffs /dev/usb-ffs/dl165 \
 *          --udc-file /sys/kernel/config/usb_gadget/dl165/UDC \
 *          --udc dummy_udc.0
 */

#define _POSIX_C_SOURCE 200809L

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/usb/ch9.h>
#include <linux/usb/functionfs.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

/*
 * 32 KB EP1 bulk read chunk: exact multiple of 512 B High-Speed packet size,
 * safely inside MediaTek MT8173 QMU's 16-bit (65,535 B) GPD length field and
 * halves syscall/interrupt overhead vs 16 KB on full-screen frames.
 */
#define DL165_EP1_CHUNK_SIZE 32768U

#include "dl165_proto.h"
#include "edid.h"
#include "framebuffer.h"
#include "gud_proto.h"
#include "usbdisp_ipc.h"

/* Helper macros for little-endian descriptor fields (USB is always LE). */
#if __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
#define CPU_TO_LE16(x) ((uint16_t)(x))
#define CPU_TO_LE32(x) ((uint32_t)(x))
#else
#define CPU_TO_LE16(x) __builtin_bswap16((uint16_t)(x))
#define CPU_TO_LE32(x) __builtin_bswap32((uint32_t)(x))
#endif

/*
 * FunctionFS v2 USB descriptors describing our single vendor-specific interface
 * with 1 Bulk OUT endpoint (EP 1 OUT, 64B Full-Speed / 512B High-Speed).
 *
 * Linux `udl` (`drivers/gpu/drm/udl/udl_main.c:247`) submits all pixel URBs
 * specifically to Bulk OUT endpoint #1 (`usb_sndbulkpipe(udev, 1)`).
 */
typedef struct {
    struct usb_interface_descriptor intf;
    struct usb_endpoint_descriptor_no_audio ep_out;
} __attribute__((packed)) dl165_intf_descs_t;

struct dl165_ffs_descs {
    struct usb_functionfs_descs_head_v2 header;
    uint32_t fs_count;
    uint32_t hs_count;
    dl165_intf_descs_t fs_descs;
    dl165_intf_descs_t hs_descs;
} __attribute__((packed));

static const struct dl165_ffs_descs g_ffs_descs = {
    .header = {
        .magic  = CPU_TO_LE32(FUNCTIONFS_DESCRIPTORS_MAGIC_V2),
        .length = CPU_TO_LE32(sizeof(struct dl165_ffs_descs)),
        /*
         * FUNCTIONFS_ALL_CTRL_RECIP is essential for DisplayLink `udl`:
         * Linux `udl` sends EDID reads (0xC0 / bRequest 0x02) and channel
         * select (0x40 / bRequest 0x12) with recipient = DEVICE (0x00),
         * not INTERFACE (0x01). Without this flag, composite.c stalls them
         * before they ever reach our ep0 loop!
         */
        .flags  = CPU_TO_LE32(FUNCTIONFS_HAS_FS_DESC |
                              FUNCTIONFS_HAS_HS_DESC |
                              FUNCTIONFS_ALL_CTRL_RECIP),
    },
    .fs_count = CPU_TO_LE32(2),
    .hs_count = CPU_TO_LE32(2),
    .fs_descs = {
        .intf = {
            .bLength            = sizeof(struct usb_interface_descriptor),
            .bDescriptorType    = USB_DT_INTERFACE,
            .bInterfaceNumber   = 0,
            .bAlternateSetting  = 0,
            .bNumEndpoints      = 1,
            .bInterfaceClass    = USB_CLASS_VENDOR_SPEC,
            .bInterfaceSubClass = 0x00,
            .bInterfaceProtocol = 0x00,
            .iInterface         = 1,
        },
        .ep_out = {
            .bLength          = sizeof(struct usb_endpoint_descriptor_no_audio),
            .bDescriptorType  = USB_DT_ENDPOINT,
            .bEndpointAddress = 1 | USB_DIR_OUT, /* EP 1 OUT */
            .bmAttributes     = USB_ENDPOINT_XFER_BULK,
            .wMaxPacketSize   = CPU_TO_LE16(64),
        },
    },
    .hs_descs = {
        .intf = {
            .bLength            = sizeof(struct usb_interface_descriptor),
            .bDescriptorType    = USB_DT_INTERFACE,
            .bInterfaceNumber   = 0,
            .bAlternateSetting  = 0,
            .bNumEndpoints      = 1,
            .bInterfaceClass    = USB_CLASS_VENDOR_SPEC,
            .bInterfaceSubClass = 0x00,
            .bInterfaceProtocol = 0x00,
            .iInterface         = 1,
        },
        .ep_out = {
            .bLength          = sizeof(struct usb_endpoint_descriptor_no_audio),
            .bDescriptorType  = USB_DT_ENDPOINT,
            .bEndpointAddress = 1 | USB_DIR_OUT, /* EP 1 OUT */
            .bmAttributes     = USB_ENDPOINT_XFER_BULK,
            .wMaxPacketSize   = CPU_TO_LE16(512),
        },
    },
};

/*
 * Legacy FunctionFS v1 descriptor header (used by older Android 3.x kernels
 * that don't understand FUNCTIONFS_DESCRIPTORS_MAGIC_V2).
 */
struct dl165_ffs_descs_v1 {
    uint32_t magic;
    uint32_t length;
    uint32_t fs_count;
    uint32_t hs_count;
    dl165_intf_descs_t fs_descs;
    dl165_intf_descs_t hs_descs;
} __attribute__((packed));

/* Human-readable USB interface string descriptor (English US, 0x0409). */
#define STR_INTF "FireHD10 DL-165 Display"
struct dl165_ffs_strings {
    struct usb_functionfs_strings_head header;
    struct {
        uint16_t code;
        const char str1[sizeof(STR_INTF)];
    } __attribute__((packed)) lang0;
} __attribute__((packed));

static const struct dl165_ffs_strings g_ffs_strings = {
    .header = {
        .magic     = CPU_TO_LE32(FUNCTIONFS_STRINGS_MAGIC),
        .length    = CPU_TO_LE32(sizeof(struct dl165_ffs_strings)),
        .str_count = CPU_TO_LE32(1),
        .lang_count = CPU_TO_LE32(1),
    },
    .lang0 = {
        .code = CPU_TO_LE16(0x0409),
        .str1 = STR_INTF,
    },
};

#define STR_INTF_GUD "FireHD10 GUD Display"
struct gud_ffs_strings {
    struct usb_functionfs_strings_head header;
    struct {
        uint16_t code;
        const char str1[sizeof(STR_INTF_GUD)];
    } __attribute__((packed)) lang0;
} __attribute__((packed));

static const struct gud_ffs_strings g_gud_ffs_strings = {
    .header = {
        .magic      = CPU_TO_LE32(FUNCTIONFS_STRINGS_MAGIC),
        .length     = CPU_TO_LE32(sizeof(struct gud_ffs_strings)),
        .str_count  = CPU_TO_LE32(1),
        .lang_count = CPU_TO_LE32(1),
    },
    .lang0 = {
        .code = CPU_TO_LE16(0x0409),
        .str1 = STR_INTF_GUD,
    },
};

/* Global stop flag flipped by SIGINT/SIGTERM for clean UDC unbinding. */
static volatile sig_atomic_t g_running = 1;

static void on_signal(int sig)
{
    (void)sig;
    g_running = 0;
}

/* Write a string to a sysfs/configfs file (e.g. binding/unbinding UDC). */
static int write_sysfs_string(const char *path, const char *value)
{
    int fd = open(path, O_WRONLY);
    if (fd < 0) {
        fprintf(stderr, "[dl165d] Failed to open %s: %s\n", path, strerror(errno));
        return -1;
    }
    size_t len = strlen(value);
    ssize_t w = write(fd, value, len);
    int saved_err = errno;
    close(fd);
    if (w < 0 || (size_t)w != len) {
        fprintf(stderr, "[dl165d] Failed to write '%s' to %s: %s\n",
                value, path, strerror(saved_err));
        return -1;
    }
    return 0;
}

/*
 * Create the framebuffer backing store:
 *   - On desktop Linux: POSIX shared memory (`/dl165_fb`) so `dl165-preview`
 *     can map it read-only with zero copies.
 *   - On Android (`bionic` has no `shm_open`): plain heap allocation (frames
 *     reach our Android receiver app over `--tcp-port 5565` on localhost).
 */
static dl165_shm_t *create_shared_fb(uint32_t width, uint32_t height)
{
#ifdef __ANDROID__
    dl165_shm_t *shm = calloc(1, sizeof(dl165_shm_t));
    if (!shm) {
        perror("[dl165d] calloc");
        return NULL;
    }
#else
    shm_unlink(DL165_SHM_NAME);
    int fd = shm_open(DL165_SHM_NAME, O_CREAT | O_RDWR, 0666);
    if (fd < 0) {
        perror("[dl165d] shm_open");
        return NULL;
    }
    /* Ensure non-root preview viewer can open shared memory if daemon runs as root. */
    (void)fchmod(fd, 0666);

    if (ftruncate(fd, (off_t)sizeof(dl165_shm_t)) < 0) {
        perror("[dl165d] ftruncate");
        close(fd);
        return NULL;
    }

    void *mem = mmap(NULL, sizeof(dl165_shm_t), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    if (mem == MAP_FAILED) {
        perror("[dl165d] mmap");
        return NULL;
    }

    dl165_shm_t *shm = (dl165_shm_t *)mem;
    memset(shm, 0, sizeof(*shm));
#endif
    shm->magic = DL165_SHM_MAGIC;
    shm->width = width;
    shm->height = height;
    shm->blanked = 0;
    shm->frame_seq = 1;
    return shm;
}

static void destroy_shared_fb(dl165_shm_t *shm)
{
    if (!shm) return;
#ifdef __ANDROID__
    free(shm);
#else
    munmap(shm, sizeof(*shm));
    shm_unlink(DL165_SHM_NAME);
#endif
}

/* Publish updated framebuffer metadata into the shared-memory header. */
static void publish_fb_to_shm(dl165_shm_t *shm, dl165_fb_t *fb)
{
    shm->width   = fb->width;
    shm->height  = fb->height;
    shm->blanked = fb->blanked ? 1U : 0U;
    if (fb->has_dirty) {
        shm->dirty_x1 = fb->dirty_x1;
        shm->dirty_y1 = fb->dirty_y1;
        shm->dirty_x2 = fb->dirty_x2;
        shm->dirty_y2 = fb->dirty_y2;
        dl165_fb_reset_dirty(fb);
    }
    __sync_synchronize();
    shm->frame_seq++;
}

/*
 * Optional TCP stream bridge (Phase 2 — Android Emulator testing).
 *
 * When `--tcp-port 5565` is passed, `dl165d` listens on 127.0.0.1:5565 and
 * forwards every raw DisplayLink `0xAF` bulk chunk received on EP1 directly
 * to a connected client (our Android receiver app over `adb reverse`).
 * This lets the Android app run the EXACT same `core/dl165_proto.c` decoder!
 */
typedef struct {
    pthread_mutex_t lock;
    int             listen_fd;
    int             client_fd;
    uint16_t        port;
    bool            is_gud_mode;
    /* Cached latest `0xAF 0xE0` Huffman table so late-joining clients get it too. */
    uint8_t         huff_pkt[5120];
    size_t          huff_pkt_len;
} tcp_bridge_t;

static int tcp_bridge_init(tcp_bridge_t *br, uint16_t port, bool is_gud_mode)
{
    pthread_mutex_init(&br->lock, NULL);
    br->listen_fd = -1;
    br->client_fd = -1;
    br->port = port;
    br->is_gud_mode = is_gud_mode;
    br->huff_pkt_len = 0U;
    if (port == 0) {
        return 0;
    }

    int fd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
    if (fd < 0) {
        perror("[dl165d] tcp socket");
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
    if (br->client_fd < 0 || len == 0) {
        return;
    }
    size_t sent = 0;
    while (sent < len && g_running) {
        ssize_t w = send(br->client_fd, data + sent, len - sent, MSG_NOSIGNAL);
        if (w < 0) {
            if (errno == EINTR) continue;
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

static void tcp_bridge_send_all(tcp_bridge_t *br, const uint8_t *data, size_t len)
{
    pthread_mutex_lock(&br->lock);
    tcp_bridge_send_all_locked(br, data, len);
    pthread_mutex_unlock(&br->lock);
}

#ifdef __ANDROID__
static bool tcp_bridge_has_client(tcp_bridge_t *br)
{
    pthread_mutex_lock(&br->lock);
    bool attached = (br->client_fd >= 0);
    pthread_mutex_unlock(&br->lock);
    return attached;
}
#endif

static void tcp_bridge_cache_huff(tcp_bridge_t *br, const uint8_t *data, size_t len)
{
    if (len == 0U || len > sizeof(br->huff_pkt)) {
        return;
    }
    pthread_mutex_lock(&br->lock);
    memcpy(br->huff_pkt, data, len);
    br->huff_pkt_len = len;
    pthread_mutex_unlock(&br->lock);
}

/* Send a synthetic BLANKMODE register write to clear or unblank the Android client. */
static void tcp_bridge_send_blank(tcp_bridge_t *br, bool blanked)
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

static void tcp_bridge_send_gud_mode(tcp_bridge_t *br, uint32_t width, uint32_t height)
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

static void tcp_bridge_send_gud_blank(tcp_bridge_t *br, bool blanked)
{
    pthread_mutex_lock(&br->lock);
    tcp_bridge_send_gud_blank_locked(br, blanked);
    pthread_mutex_unlock(&br->lock);
}

static void tcp_bridge_send_gud_rect(tcp_bridge_t *br,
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

/* Accept a waiting client (non-blocking) and immediately replay current modeset. */
static void tcp_bridge_poll_accept(tcp_bridge_t *br, const dl165_fb_t *fb)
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

static void tcp_bridge_close(tcp_bridge_t *br)
{
    pthread_mutex_lock(&br->lock);
    if (br->client_fd >= 0) close(br->client_fd);
    if (br->listen_fd >= 0) close(br->listen_fd);
    br->client_fd = -1;
    br->listen_fd = -1;
    pthread_mutex_unlock(&br->lock);
    pthread_mutex_destroy(&br->lock);
}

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

/* Shared context passed to the EP1 bulk reader thread. */
typedef struct {
    int               ep1_fd;
    const char       *ep1_path;
    bool              is_gud_mode;
    dl165_proto_t    *proto;
    gud_proto_t      *gud_proto;
    pthread_mutex_t  *gud_lock;
    pthread_cond_t   *gud_cond;
    pthread_cond_t   *gud_done_cond;
    gud_xfer_state_t *gud_xfer;
    dl165_fb_t       *fb;
    dl165_shm_t      *shm;
    tcp_bridge_t     *bridge;
    bool              verbose;
} ep1_ctx_t;

/*
 * Reopen `ep1` after ESHUTDOWN/ENODEV so FunctionFS clears any sticky
 * `epfile->error` flag left behind by a USB suspend or unplug (stops kernel
 * `ffs_epfile_io` ratelimit spam on legacy Android 3.18 kernels).
 */
static void reopen_ep1_fd(ep1_ctx_t *ctx)
{
    if (!ctx->ep1_path || !g_running) {
        return;
    }
    pthread_mutex_lock(ctx->gud_lock);
    int old_fd = ctx->ep1_fd;
    ctx->ep1_fd = -1;
    pthread_mutex_unlock(ctx->gud_lock);
    if (old_fd >= 0) {
        close(old_fd);
    }

    int new_fd = open(ctx->ep1_path, O_RDONLY);
    if (new_fd < 0) {
        return;
    }
    if (!g_running) {
        close(new_fd);
        return;
    }
    pthread_mutex_lock(ctx->gud_lock);
    ctx->ep1_fd = new_fd;
    pthread_mutex_unlock(ctx->gud_lock);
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
    ep1_ctx_t *ctx = (ep1_ctx_t *)arg;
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

    while (g_running) {
        pthread_mutex_lock(ctx->gud_lock);
        while (g_running && !ctx->gud_xfer->active) {
            struct timespec ts;
            clock_gettime(CLOCK_REALTIME, &ts);
            ts.tv_nsec += 50 * 1000 * 1000;
            if (ts.tv_nsec >= 1000000000L) {
                ts.tv_sec += 1;
                ts.tv_nsec -= 1000000000L;
            }
            (void)pthread_cond_timedwait(ctx->gud_cond, ctx->gud_lock, &ts);
            if (!ctx->gud_xfer->active) {
                dl165_fb_t fb_snap = *ctx->fb;
                pthread_mutex_unlock(ctx->gud_lock);
                tcp_bridge_poll_accept(ctx->bridge, &fb_snap);
                pthread_mutex_lock(ctx->gud_lock);
            }
        }
        if (!g_running) {
            pthread_mutex_unlock(ctx->gud_lock);
            break;
        }
        gud_xfer_state_t xfer = *ctx->gud_xfer;
        pthread_mutex_unlock(ctx->gud_lock);

        if (xfer.expected_wire_len == 0U || xfer.expected_wire_len > GUD_MAX_BUFFER_SIZE) {
            pthread_mutex_lock(ctx->gud_lock);
            if (ctx->gud_xfer->seq == xfer.seq) {
                ctx->gud_xfer->active = false;
                pthread_cond_signal(ctx->gud_done_cond);
            }
            pthread_mutex_unlock(ctx->gud_lock);
            continue;
        }

        uint32_t received = xfer.received_len;
        bool aborted = false;
        while (g_running && received < xfer.expected_wire_len) {
            uint32_t rem = xfer.expected_wire_len - received;
            size_t req_len = (rem >= DL165_EP1_CHUNK_SIZE)
                ? DL165_EP1_CHUNK_SIZE
                : (((size_t)rem + 511U) & ~511U);
            if (req_len == 0U) {
                req_len = 512U;
            }
            if (ctx->ep1_fd < 0) {
                struct timespec ts = {0, 20 * 1000 * 1000};
                nanosleep(&ts, NULL);
                reopen_ep1_fd(ctx);
                pthread_mutex_lock(ctx->gud_lock);
                bool still_mine = ctx->gud_xfer->active && (ctx->gud_xfer->seq == xfer.seq);
                pthread_mutex_unlock(ctx->gud_lock);
                if (!still_mine) {
                    aborted = true;
                    break;
                }
                continue;
            }
            ssize_t n = read(ctx->ep1_fd, xfer_buf + received, req_len);
            if (n < 0) {
                int err = errno;
                if (err == EINTR || err == EAGAIN || err == ESHUTDOWN || err == ENODEV) {
                    struct timespec ts = {0, 20 * 1000 * 1000};
                    nanosleep(&ts, NULL);
                    if (err == ESHUTDOWN || err == ENODEV) {
                        reopen_ep1_fd(ctx);
                    }
                    pthread_mutex_lock(ctx->gud_lock);
                    bool still_mine = ctx->gud_xfer->active && (ctx->gud_xfer->seq == xfer.seq);
                    pthread_mutex_unlock(ctx->gud_lock);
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
            pthread_mutex_lock(ctx->gud_lock);
            bool still_mine = ctx->gud_xfer->active && (ctx->gud_xfer->seq == xfer.seq);
            if (still_mine) {
                ctx->gud_xfer->received_len = received;
            }
            pthread_mutex_unlock(ctx->gud_lock);
            if (!still_mine) {
                aborted = true;
                break;
            }
        }

        if (aborted || !g_running || received < xfer.expected_wire_len) {
            pthread_mutex_lock(ctx->gud_lock);
            if (ctx->gud_xfer->seq == xfer.seq) {
                ctx->gud_xfer->active = false;
                pthread_cond_signal(ctx->gud_done_cond);
            }
            pthread_mutex_unlock(ctx->gud_lock);
            continue;
        }

        bool is_lz4 = (xfer.compression == GUD_COMPRESSION_LZ4);
        bool send_ok = false;

        pthread_mutex_lock(ctx->gud_lock);
        if (ctx->gud_xfer->seq == xfer.seq) {
            ctx->gud_xfer->active = false;
            pthread_cond_signal(ctx->gud_done_cond);
            ctx->gud_proto->total_bulk_bytes += (uint64_t)xfer.expected_wire_len;
            ctx->gud_proto->total_rects++;
            if (is_lz4) {
                ctx->gud_proto->total_lz4_rects++;
            }
#ifndef __ANDROID__
            if (gud_proto_apply_rect(ctx->fb, xfer.x, xfer.y, xfer.width, xfer.height,
                                     is_lz4, xfer_buf, xfer.expected_wire_len,
                                     lz4_scratch, GUD_MAX_BUFFER_SIZE) == 0) {
                ctx->fb->blanked = false;
                publish_fb_to_shm(ctx->shm, ctx->fb);
            } else {
                fprintf(stderr, "[dl165d] Failed to apply GUD rect (%u,%u %ux%u lz4=%d len=%u)\n",
                        xfer.x, xfer.y, xfer.width, xfer.height,
                        is_lz4 ? 1 : 0, xfer.expected_wire_len);
            }
#endif
            send_ok = true;
        }
        dl165_fb_t fb_snap = *ctx->fb;
        pthread_mutex_unlock(ctx->gud_lock);

        if (send_ok) {
            tcp_bridge_poll_accept(ctx->bridge, &fb_snap);
            tcp_bridge_send_gud_rect(ctx->bridge, xfer.x, xfer.y, xfer.width, xfer.height,
                                     is_lz4, xfer_buf, xfer.expected_wire_len);
        }
    }

    free(lz4_scratch);
    free(xfer_buf);
    fprintf(stderr, "[dl165d] GUD EP1 bulk reader thread exiting.\n");
    return NULL;
}

/*
 * EP1 Bulk OUT Reader Thread (DL-165 mode):
 * Continuously reads 32 KB chunks sent by Linux `udl` (`udl_submit_urb`)
 * and decodes them into the shared RGB565 framebuffer (and optionally forwards
 * the raw `0xAF` stream over TCP to our Android receiver app).
 *
 * Why 32 KB instead of 64 KB?
 * On MediaTek MT8173 (`musb-mtu3d`), the USB QMU DMA descriptor stores the
 * RX buffer length in a 16-bit field (`0..65535`). Passing 65536 (`0x10000`)
 * overflows to 0 and triggers `[MU3D][Q]RX EP1 Recv Length error`! Using 32 KB
 * (`DL165_EP1_CHUNK_SIZE`, exact multiple of 512 B) cuts syscall overhead in
 * half while staying well under the 65,535 B hardware limit.
 */
static void *ep1_reader_thread(void *arg)
{
    ep1_ctx_t *ctx = (ep1_ctx_t *)arg;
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

    while (g_running) {
        tcp_bridge_poll_accept(ctx->bridge, ctx->fb);

        if (ctx->ep1_fd < 0) {
            struct timespec ts = {0, 20 * 1000 * 1000};
            nanosleep(&ts, NULL);
            reopen_ep1_fd(ctx);
            continue;
        }
        ssize_t n = read(ctx->ep1_fd, buf, buf_size);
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
                    reopen_ep1_fd(ctx);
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
            tcp_bridge_cache_huff(ctx->bridge, buf, (size_t)n);
        }

        /* In verbose mode, hex-dump the first 32 bytes of the first 20 EP1 packets. */
        if (ctx->verbose && verbose_pkts_logged < 20U) {
            size_t dump_n = ((size_t)n < 32U) ? (size_t)n : 32U;
            fprintf(stderr, "[dl165d] EP1 pkt #%u (%zd B): ", verbose_pkts_logged + 1U, n);
            for (size_t i = 0U; i < dump_n; i++) {
                fprintf(stderr, "%02x", buf[i]);
            }
            fprintf(stderr, "%s\n", ((size_t)n > dump_n) ? "..." : "");
            verbose_pkts_logged++;
        }

        /* Accept a newly connecting Android client before forwarding bytes. */
        tcp_bridge_poll_accept(ctx->bridge, ctx->fb);

#ifdef __ANDROID__
        /*
         * On Android, `com.firehd10.dl165` decodes the raw `0xAF` stream itself
         * directly into an `ANativeWindow` Surface. Skip redundant pixel
         * decoding in `dl165d` while the app is connected, except for tiny
         * control/modeset chunks (<= 256 bytes) and Huffman table uploads so
         * we still track width/height/table state for reconnects.
         */
        uint32_t prev_w = ctx->fb->width;
        uint32_t prev_h = ctx->fb->height;
        bool prev_blank = ctx->fb->blanked;
        uint32_t prev_base16 = ctx->proto->base16_addr;
        uint32_t prev_stride16 = ctx->proto->stride16_bytes;
        uint8_t prev_depth = ctx->proto->regs[DL165_REG_COLORDEPTH];
        if (!tcp_bridge_has_client(ctx->bridge) || (size_t)n <= 256U || is_huff_pkt) {
            dl165_proto_feed_bulk(ctx->proto, buf, (size_t)n);
        }
        if (ctx->verbose &&
            (ctx->fb->width != prev_w || ctx->fb->height != prev_h ||
             ctx->fb->blanked != prev_blank ||
             ctx->proto->base16_addr != prev_base16 ||
             ctx->proto->stride16_bytes != prev_stride16 ||
             ctx->proto->regs[DL165_REG_COLORDEPTH] != prev_depth)) {
            fprintf(stderr, "[dl165d] Regs: %ux%u blank=%d base16=0x%06x stride16=%u depth=0x%02x\n",
                    ctx->fb->width, ctx->fb->height, ctx->fb->blanked ? 1 : 0,
                    ctx->proto->base16_addr, ctx->proto->stride16_bytes,
                    ctx->proto->regs[DL165_REG_COLORDEPTH]);
        }
#else
        dl165_proto_feed_bulk(ctx->proto, buf, (size_t)n);
        if (ctx->fb->has_dirty) {
            publish_fb_to_shm(ctx->shm, ctx->fb);
        }
#endif

        if (ctx->verbose && ctx->proto->unknown_opcodes > prev_unknown &&
            ctx->proto->unknown_opcodes <= 32U) {
            size_t dump_n = ((size_t)n < 32U) ? (size_t)n : 32U;
            fprintf(stderr, "[dl165d] Unknown opcode in pkt (%zd B): ", n);
            for (size_t i = 0U; i < dump_n; i++) {
                fprintf(stderr, "%02x", buf[i]);
            }
            fprintf(stderr, "%s\n", ((size_t)n > dump_n) ? "..." : "");
            prev_unknown = ctx->proto->unknown_opcodes;
        }

        /* Forward the exact raw DisplayLink bytes to the Android bridge if attached. */
        tcp_bridge_send_all(ctx->bridge, buf, (size_t)n);
    }

    free(buf);
    fprintf(stderr, "[dl165d] EP1 bulk reader thread exiting.\n");
    return NULL;
}

/*
 * Demo mode (`--demo`): draws a smooth animated color gradient + moving bar
 * directly into `/dl165_fb` so you can verify `dl165-preview` (SDL2 over
 * Wayland/X11) even without loading `dummy_hcd`.
 */
static int run_demo_mode(dl165_shm_t *shm, dl165_fb_t *fb)
{
    fprintf(stderr, "[dl165d] Running --demo mode (%ux%u). Press Ctrl+C to stop.\n",
            fb->width, fb->height);
    uint32_t tick = 0;

    while (g_running) {
        for (uint32_t y = 0; y < fb->height; y++) {
            uint8_t g = (uint8_t)((y * 63U) / fb->height);
            for (uint32_t x = 0; x < fb->width; x++) {
                uint8_t r = (uint8_t)(((x + tick * 4U) * 31U) / fb->width) & 0x1FU;
                uint8_t b = (uint8_t)((((fb->width - x) + tick * 2U) * 31U) / fb->width) & 0x1FU;
                uint16_t px = (uint16_t)((r << 11) | (g << 5) | b);
                fb->pixels[y * fb->width + x] = px;
            }
        }
        fb->has_dirty = true;
        fb->dirty_x1 = 0;
        fb->dirty_y1 = 0;
        fb->dirty_x2 = fb->width;
        fb->dirty_y2 = fb->height;
        publish_fb_to_shm(shm, fb);

        tick++;
        struct timespec ts = {0, 33 * 1000 * 1000}; /* ~30 fps */
        nanosleep(&ts, NULL);
    }
    return 0;
}

static void print_usage(const char *prog)
{
    fprintf(stderr,
            "Usage:\n"
            "  %s --demo [--width W] [--height H]\n"
            "  %s [--proto dl165|gud] --ffs /dev/usb-ffs/dl165 [--udc-file PATH --udc UDC_NAME] [--tcp-port PORT] [--width W] [--height H] [--verbose]\n",
            prog, prog);
}

int main(int argc, char **argv)
{
    bool demo_mode = false;
    bool verbose = false;
    bool is_gud_mode = false;
    const char *ffs_dir = "/dev/usb-ffs/dl165";
    const char *udc_file = NULL;
    const char *udc_name = NULL;
    uint16_t tcp_port = 0;
    uint16_t width = 1280;
    uint16_t height = 800;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--demo") == 0) {
            demo_mode = true;
        } else if (strcmp(argv[i], "--verbose") == 0) {
            verbose = true;
        } else if (strcmp(argv[i], "--proto") == 0 && i + 1 < argc) {
            const char *p = argv[++i];
            if (strcmp(p, "dl165") == 0) {
                is_gud_mode = false;
            } else if (strcmp(p, "gud") == 0) {
                is_gud_mode = true;
            } else {
                fprintf(stderr, "[dl165d] Unknown protocol '%s' (expected 'dl165' or 'gud').\n", p);
                print_usage(argv[0]);
                return 1;
            }
        } else if (strcmp(argv[i], "--ffs") == 0 && i + 1 < argc) {
            ffs_dir = argv[++i];
        } else if (strcmp(argv[i], "--udc-file") == 0 && i + 1 < argc) {
            udc_file = argv[++i];
        } else if (strcmp(argv[i], "--udc") == 0 && i + 1 < argc) {
            udc_name = argv[++i];
        } else if (strcmp(argv[i], "--tcp-port") == 0 && i + 1 < argc) {
            tcp_port = (uint16_t)atoi(argv[++i]);
        } else if (strcmp(argv[i], "--width") == 0 && i + 1 < argc) {
            width = (uint16_t)atoi(argv[++i]);
        } else if (strcmp(argv[i], "--height") == 0 && i + 1 < argc) {
            height = (uint16_t)atoi(argv[++i]);
        } else {
            print_usage(argv[0]);
            return 1;
        }
    }

    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);

    dl165_shm_t *shm = create_shared_fb(width, height);
    if (!shm) {
        return 1;
    }

    dl165_fb_t fb;
    dl165_fb_init(&fb, (uint16_t *)shm->pixels, DL165_MAX_FB_BYTES / 2U, width, height);

    if (demo_mode) {
        int rc = run_demo_mode(shm, &fb);
        destroy_shared_fb(shm);
        return rc;
    }

    dl165_proto_t proto;
    gud_proto_t gud_proto;
    pthread_mutex_t gud_lock = PTHREAD_MUTEX_INITIALIZER;
    pthread_cond_t gud_cond = PTHREAD_COND_INITIALIZER;
    pthread_cond_t gud_done_cond = PTHREAD_COND_INITIALIZER;
    gud_xfer_state_t gud_xfer;
    memset(&gud_xfer, 0, sizeof(gud_xfer));

    if (is_gud_mode) {
        gud_proto_init(&gud_proto, &fb, width, height, 60);
    } else {
        dl165_proto_init(&proto, &fb, width, height, 60);
    }

    /* 1. Open FunctionFS control endpoint (`ep0`) and write descriptors + strings. */
    char ep0_path[256];
    char ep1_path[256];
    snprintf(ep0_path, sizeof(ep0_path), "%s/ep0", ffs_dir);
    snprintf(ep1_path, sizeof(ep1_path), "%s/ep1", ffs_dir);

    int ep0_fd = open(ep0_path, O_RDWR);
    if (ep0_fd < 0) {
        fprintf(stderr, "[dl165d] Cannot open %s: %s\n", ep0_path, strerror(errno));
        fprintf(stderr, "[dl165d] Hint: run scripts/setup_dummy_gadget.sh first.\n");
        return 1;
    }

    /*
     * Write FunctionFS descriptors to ep0 with clean backward compatibility:
     *   - In DL-165 mode: try V2 + FUNCTIONFS_ALL_CTRL_RECIP first (needed
     *     for `udl.ko` device-recipient requests), then V2 FS+HS, then V1.
     *   - In GUD mode: all requests are standard `USB_RECIP_INTERFACE`, so
     *     use V2 FS+HS (no ALL_CTRL_RECIP) with legacy V1 fallback.
     */
    bool wrote_descs = false;
    if (!is_gud_mode) {
        if (write(ep0_fd, &g_ffs_descs, sizeof(g_ffs_descs)) == (ssize_t)sizeof(g_ffs_descs)) {
            wrote_descs = true;
        } else if (errno == EINVAL || errno == ENOSYS) {
            fprintf(stderr, "[dl165d] V2+ALL_CTRL_RECIP rejected (%s); trying V2 FS+HS...\n",
                    strerror(errno));
        } else {
            perror("[dl165d] write(ep0 descriptors)");
            close(ep0_fd);
            return 1;
        }
    }
    if (!wrote_descs) {
        struct dl165_ffs_descs v2_basic = g_ffs_descs;
        v2_basic.header.flags = CPU_TO_LE32(FUNCTIONFS_HAS_FS_DESC | FUNCTIONFS_HAS_HS_DESC);
        if (write(ep0_fd, &v2_basic, sizeof(v2_basic)) != (ssize_t)sizeof(v2_basic)) {
            struct dl165_ffs_descs_v1 v1 = {
                .magic    = CPU_TO_LE32(FUNCTIONFS_DESCRIPTORS_MAGIC),
                .length   = CPU_TO_LE32(sizeof(struct dl165_ffs_descs_v1)),
                .fs_count = g_ffs_descs.fs_count,
                .hs_count = g_ffs_descs.hs_count,
                .fs_descs = g_ffs_descs.fs_descs,
                .hs_descs = g_ffs_descs.hs_descs,
            };
            fprintf(stderr, "[dl165d] V2 FS+HS rejected (%s); trying legacy V1...\n",
                    strerror(errno));
            if (write(ep0_fd, &v1, sizeof(v1)) != (ssize_t)sizeof(v1)) {
                perror("[dl165d] write(ep0 v1 descriptors)");
                close(ep0_fd);
                return 1;
            }
        }
    }
    const void *strs = is_gud_mode ? (const void *)&g_gud_ffs_strings
                                   : (const void *)&g_ffs_strings;
    size_t strs_len = is_gud_mode ? sizeof(g_gud_ffs_strings)
                                  : sizeof(g_ffs_strings);
    if (write(ep0_fd, strs, strs_len) != (ssize_t)strs_len) {
        perror("[dl165d] write(ep0 strings)");
        close(ep0_fd);
        return 1;
    }
    fprintf(stderr, "[dl165d] Registered FunctionFS descriptors on %s (proto=%s)\n",
            ep0_path, is_gud_mode ? "gud" : "dl165");

    /* 2. Open Bulk OUT endpoint (`ep1`) created automatically by the kernel. */
    int ep1_fd = open(ep1_path, O_RDONLY);
    if (ep1_fd < 0) {
        fprintf(stderr, "[dl165d] Cannot open %s: %s\n", ep1_path, strerror(errno));
        close(ep0_fd);
        return 1;
    }

    /* 3. Optional TCP raw-stream bridge (for Android Emulator Phase 2 & tablet UI). */
    tcp_bridge_t bridge;
    if (tcp_bridge_init(&bridge, tcp_port, is_gud_mode) != 0) {
        close(ep1_fd);
        close(ep0_fd);
        return 1;
    }

    /* 4. Start EP1 reader thread before binding UDC so we never miss early URBs. */
    ep1_ctx_t ep1_ctx = {
        .ep1_fd        = ep1_fd,
        .ep1_path      = ep1_path,
        .is_gud_mode   = is_gud_mode,
        .proto         = is_gud_mode ? NULL : &proto,
        .gud_proto     = is_gud_mode ? &gud_proto : NULL,
        .gud_lock      = &gud_lock,
        .gud_cond      = &gud_cond,
        .gud_done_cond = &gud_done_cond,
        .gud_xfer      = &gud_xfer,
        .fb            = &fb,
        .shm           = shm,
        .bridge        = &bridge,
        .verbose       = verbose,
    };
    pthread_t ep1_tid;
    void *(*reader_fn)(void *) = is_gud_mode ? ep1_gud_reader_thread : ep1_reader_thread;
    if (pthread_create(&ep1_tid, NULL, reader_fn, &ep1_ctx) != 0) {
        perror("[dl165d] pthread_create");
        close(ep1_fd);
        close(ep0_fd);
        return 1;
    }

    /* 4. Bind the USB gadget to the UDC (e.g. `dummy_udc.0`) so the host sees us! */
    if (udc_file && udc_name) {
        fprintf(stderr, "[dl165d] Binding USB gadget to UDC '%s'...\n", udc_name);
        if (write_sysfs_string(udc_file, udc_name) != 0) {
            g_running = 0;
        }
    }

    /* 5. Main EP0 event loop: process USB lifecycle & control requests. */
    while (g_running) {
        struct usb_functionfs_event ev;
        ssize_t n = read(ep0_fd, &ev, sizeof(ev));
        if (n < 0) {
            if (errno == EINTR) continue;
            /*
             * EIDRM means "the control request you were about to answer was
             * cancelled" - the host reset or unplugged the cable in the
             * middle of a transfer (e.g. while reading the EDID). FunctionFS
             * clears this state as soon as we report it, so it is harmless:
             * keep serving instead of exiting (exiting would unbind the UDC
             * and make the tablet vanish from the host's USB bus).
             */
            if (errno == EIDRM) {
                fprintf(stderr, "[dl165d] EP0 control request cancelled by host; continuing\n");
                continue;
            }
            fprintf(stderr, "[dl165d] EP0 read error: %s\n", strerror(errno));
            break;
        }
        if (n != (ssize_t)sizeof(ev)) {
            continue;
        }

        switch (ev.type) {
        case FUNCTIONFS_BIND:
            fprintf(stderr, "[dl165d] USB event: BIND\n");
            break;
        case FUNCTIONFS_UNBIND:
        case FUNCTIONFS_DISABLE:
        case FUNCTIONFS_SUSPEND: {
            const char *ev_name = (ev.type == FUNCTIONFS_UNBIND) ? "UNBIND" :
                                  (ev.type == FUNCTIONFS_DISABLE) ? "DISABLE" : "SUSPEND";
            fprintf(stderr, "[dl165d] USB event: %s — clearing screen\n", ev_name);
            if (is_gud_mode) {
                pthread_mutex_lock(&gud_lock);
                gud_xfer.seq++;
                gud_xfer.active = false;
                pthread_cond_broadcast(&gud_done_cond);
                if (fb.pixels && fb.width > 0U && fb.height > 0U) {
                    memset(fb.pixels, 0, (size_t)fb.width * (size_t)fb.height * sizeof(uint16_t));
                }
                fb.blanked = true;
                fb.has_dirty = true;
                fb.dirty_x1 = 0U;
                fb.dirty_y1 = 0U;
                fb.dirty_x2 = fb.width;
                fb.dirty_y2 = fb.height;
                publish_fb_to_shm(shm, &fb);
                pthread_mutex_unlock(&gud_lock);
                tcp_bridge_send_gud_blank(&bridge, true);
            } else {
                if (fb.pixels && fb.width > 0U && fb.height > 0U) {
                    memset(fb.pixels, 0, (size_t)fb.width * (size_t)fb.height * sizeof(uint16_t));
                }
                fb.blanked = true;
                fb.has_dirty = true;
                fb.dirty_x1 = 0U;
                fb.dirty_y1 = 0U;
                fb.dirty_x2 = fb.width;
                fb.dirty_y2 = fb.height;
                publish_fb_to_shm(shm, &fb);
                tcp_bridge_send_blank(&bridge, true);
            }
            break;
        }
        case FUNCTIONFS_ENABLE:
            fprintf(stderr, "[dl165d] USB event: ENABLE (host configured interface!)\n");
            if (!is_gud_mode) {
                fb.blanked = false;
                publish_fb_to_shm(shm, &fb);
                tcp_bridge_send_blank(&bridge, false);
            }
            break;
        case FUNCTIONFS_RESUME:
            fprintf(stderr, "[dl165d] USB event: RESUME\n");
            break;
        case FUNCTIONFS_SETUP: {
            const struct usb_ctrlrequest *req = &ev.u.setup;
            uint16_t wValue  = CPU_TO_LE16(req->wValue);
            uint16_t wIndex  = CPU_TO_LE16(req->wIndex);
            uint16_t wLength = CPU_TO_LE16(req->wLength);
            bool is_in = (req->bRequestType & USB_DIR_IN) != 0;

            /* 4 KB buffer covers GUD GET_CONNECTOR_MODES (3072 B) and EDID (2048 B). */
            uint8_t reply[4096];

            if (is_gud_mode) {
                if (is_in) {
                    pthread_mutex_lock(&gud_lock);
                    int rc = gud_proto_handle_ep0_in(&gud_proto,
                                                     req->bRequestType,
                                                     req->bRequest,
                                                     wValue, wIndex, wLength,
                                                     reply, sizeof(reply));
                    pthread_mutex_unlock(&gud_lock);
                    if (rc < 0) {
                        fprintf(stderr, "[dl165d] GUD stall EP0 IN: type=0x%02x req=0x%02x val=0x%04x idx=0x%04x len=%u\n",
                                req->bRequestType, req->bRequest, wValue, wIndex, wLength);
                        (void)read(ep0_fd, reply, 0);
                    } else {
                        if (verbose && req->bRequest != GUD_REQ_GET_STATUS) {
                            fprintf(stderr, "[dl165d] GUD EP0 IN:  req=0x%02x val=0x%04x len=%u -> %d B\n",
                                    req->bRequest, wValue, wLength, rc);
                        }
                        if (write(ep0_fd, reply, (size_t)rc) < 0) {
                            perror("[dl165d] GUD EP0 IN write");
                        }
                    }
                } else {
                    size_t to_read = (wLength < sizeof(reply)) ? wLength : sizeof(reply);
                    ssize_t got = read(ep0_fd, reply, to_read);
                    if (got < 0) {
                        perror("[dl165d] GUD EP0 OUT read");
                    } else {
                        pthread_mutex_lock(&gud_lock);
                        int evt = gud_proto_handle_ep0_out(&gud_proto,
                                                           req->bRequestType,
                                                           req->bRequest,
                                                           wValue, wIndex,
                                                           reply, (size_t)got);
                        bool do_mode = false;
                        bool do_blank = false;
                        uint32_t mw = fb.width, mh = fb.height;
                        bool is_blank = fb.blanked;
                        if (evt == GUD_EVT_BUFFER_ARMED) {
                            /*
                             * Wait briefly for the previous transfer to finish reading
                             * from EP1 so back-to-back SET_BUFFER requests never clobber
                             * `gud_xfer` and trigger a 3-second host timeout (-110).
                             */
                            if (gud_xfer.active) {
                                struct timespec ts;
                                clock_gettime(CLOCK_REALTIME, &ts);
                                ts.tv_nsec += 500 * 1000 * 1000;
                                if (ts.tv_nsec >= 1000000000L) {
                                    ts.tv_sec += 1;
                                    ts.tv_nsec -= 1000000000L;
                                }
                                while (g_running && gud_xfer.active) {
                                    if (pthread_cond_timedwait(&gud_done_cond, &gud_lock, &ts) == ETIMEDOUT) {
                                        break;
                                    }
                                }
                            }
                            gud_xfer.seq++;
                            gud_xfer.x = gud_proto.pending_buf.x;
                            gud_xfer.y = gud_proto.pending_buf.y;
                            gud_xfer.width = gud_proto.pending_buf.width;
                            gud_xfer.height = gud_proto.pending_buf.height;
                            gud_xfer.uncompressed_len = gud_proto.pending_buf.length;
                            gud_xfer.expected_wire_len = gud_proto.pending_buf.wire_length;
                            gud_xfer.received_len = 0U;
                            gud_xfer.compression = gud_proto.pending_buf.compression;
                            gud_xfer.active = true;
                            pthread_cond_signal(&gud_cond);
                        } else if (evt == GUD_EVT_MODE_CHANGED) {
                            publish_fb_to_shm(shm, &fb);
                            mw = fb.width;
                            mh = fb.height;
                            do_mode = true;
                        } else if (evt == GUD_EVT_BLANK_CHANGED) {
                            publish_fb_to_shm(shm, &fb);
                            is_blank = fb.blanked;
                            do_blank = true;
                        }
                        pthread_mutex_unlock(&gud_lock);

                        if (verbose && req->bRequest != GUD_REQ_SET_BUFFER) {
                            fprintf(stderr, "[dl165d] GUD EP0 OUT: req=0x%02x val=0x%04x len=%u (got=%zd B) evt=%d\n",
                                    req->bRequest, wValue, wLength, got, evt);
                        }
                        if (do_mode) {
                            tcp_bridge_send_gud_mode(&bridge, mw, mh);
                        }
                        if (do_blank) {
                            tcp_bridge_send_gud_blank(&bridge, is_blank);
                        }
                    }
                }
                break;
            }

            int rc = dl165_proto_handle_ep0(&proto,
                                            req->bRequestType,
                                            req->bRequest,
                                            wValue, wIndex, wLength,
                                            reply, sizeof(reply));
            /* In verbose mode, log every EP0 request except repetitive 1-byte EDID reads. */
            bool log_ep0 = verbose &&
                           !(req->bRequest == DL165_USB_REQ_EDID_READ &&
                             wLength == 2U && wValue != 0U);
            if (rc < 0) {
                fprintf(stderr, "[dl165d] Stalling unknown EP0 req: type=0x%02x req=0x%02x val=0x%04x idx=0x%04x len=%u\n",
                        req->bRequestType, req->bRequest, wValue, wIndex, wLength);
                /* FunctionFS convention: opposite-direction 0-byte transfer stalls EP0. */
                if (is_in) {
                    (void)read(ep0_fd, reply, 0);
                } else {
                    (void)write(ep0_fd, reply, 0);
                }
            } else if (is_in) {
                if (log_ep0) {
                    fprintf(stderr, "[dl165d] EP0 IN:  type=0x%02x req=0x%02x val=0x%04x idx=0x%04x len=%u -> %d B\n",
                            req->bRequestType, req->bRequest, wValue, wIndex, wLength, rc);
                }
                if (write(ep0_fd, reply, (size_t)rc) < 0) {
                    perror("[dl165d] EP0 IN write");
                }
            } else {
                /* OUT request (e.g. channel select 0x12, RAM write 0x03). */
                size_t to_read = (wLength < sizeof(reply)) ? wLength : sizeof(reply);
                ssize_t got = read(ep0_fd, reply, to_read);
                if (got < 0) {
                    perror("[dl165d] EP0 OUT read");
                } else {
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
                    dl165_proto_handle_ep0_out_data(&proto,
                                                    req->bRequest,
                                                    wValue, wIndex,
                                                    reply, (size_t)got);
                }
            }
            break;
        }
        default:
            break;
        }
    }

    /* Clean shutdown: unbind UDC first so host sees a clean unplug and EP1 read returns. */
    g_running = 0;
    pthread_mutex_lock(&gud_lock);
    gud_xfer.seq++;
    gud_xfer.active = false;
    pthread_cond_broadcast(&gud_cond);
    pthread_cond_broadcast(&gud_done_cond);
    pthread_mutex_unlock(&gud_lock);

    if (udc_file) {
        /* Android's `android_usb/android0/enable` disables with "0"; configfs UDC uses "\n". */
        const char *unbind_val = (udc_name && strcmp(udc_name, "1") == 0) ? "0" : "\n";
        fprintf(stderr, "[dl165d] Unbinding UDC...\n");
        (void)write_sysfs_string(udc_file, unbind_val);
    }

    /* Closing ep1_fd wakes the reader thread cleanly (portable to Android bionic). */
    pthread_mutex_lock(&gud_lock);
    int cur_ep1_fd = ep1_ctx.ep1_fd;
    ep1_ctx.ep1_fd = -1;
    pthread_mutex_unlock(&gud_lock);
    if (cur_ep1_fd >= 0) {
        close(cur_ep1_fd);
    }
    pthread_join(ep1_tid, NULL);

    tcp_bridge_close(&bridge);
    close(ep0_fd);
    if (is_gud_mode) {
        fprintf(stderr, "[dl165d] Shutdown complete (GUD). Bulk bytes=%llu rects=%llu lz4_rects=%llu ep0_reqs=%llu\n",
                (unsigned long long)gud_proto.total_bulk_bytes,
                (unsigned long long)gud_proto.total_rects,
                (unsigned long long)gud_proto.total_lz4_rects,
                (unsigned long long)gud_proto.total_ep0_reqs);
    } else {
        dl165_proto_destroy(&proto);
        fprintf(stderr, "[dl165d] Shutdown complete. Bulk bytes=%llu cmds=%llu pixels=%llu unknown=%llu\n",
                (unsigned long long)proto.total_bulk_bytes,
                (unsigned long long)proto.total_commands,
                (unsigned long long)proto.total_pixels_written,
                (unsigned long long)proto.unknown_opcodes);
    }
    destroy_shared_fb(shm);
    return 0;
}
