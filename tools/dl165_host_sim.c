/*
 * dl165_host_sim.c — Host-side DisplayLink DL-165 USB test sender (libusb-1.0).
 *
 * Why this tool exists:
 *   Linux's virtual USB simulator (`dummy_hcd`) only provides `EP 2 OUT`
 *   (no `EP 1 OUT`), whereas the kernel's `udl.ko` driver hardcodes `EP 1 OUT`.
 *   Additionally, Fedora 45's `mutter 51.1` has an upstream crash when a 3rd
 *   DRM GPU hotplugs onto a dual-GPU laptop.
 *
 * What this tool does:
 *   It acts like a real Linux `udl.ko` host driver over the `dummy_hcd` virtual
 *   USB cable — except it auto-detects whichever Bulk OUT endpoint `dummy_hcd`
 *   assigned (`0x02`):
 *     1. Reads our gadget's 128-byte EDID over EP0 (`bRequest 0x02`)
 *     2. Sends the 16-byte standard channel handshake over EP0 (`bRequest 0x12`)
 *     3. Sends DisplayLink modeset registers (`0xAF 0x20 ...`) over Bulk OUT
 *     4. Streams live animated frames compressed with Linux `udl`'s exact
 *        `0xAF 0x6B` (WRITERLX16) format over Bulk OUT, logging FPS & MB/s!
 */

#define _POSIX_C_SOURCE 200809L

#include <libusb.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "dl165_proto.h"
#include "edid.h"

/* Default safe test USB ID (won't auto-bind udl.ko on your live GNOME desktop). */
#define DEFAULT_VID 0x1D6BU
#define DEFAULT_PID 0x0165U

static volatile sig_atomic_t g_running = 1;

static void on_signal(int sig)
{
    (void)sig;
    g_running = 0;
}

static uint64_t monotonic_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000L);
}

/* Discover the first Bulk OUT endpoint on interface 0 of `dev`. */
static int find_bulk_out_endpoint(libusb_device *dev, uint8_t *out_ep)
{
    struct libusb_config_descriptor *cfg = NULL;
    int rc = libusb_get_active_config_descriptor(dev, &cfg);
    if (rc != 0) {
        return rc;
    }

    int found = LIBUSB_ERROR_NOT_FOUND;
    for (int i = 0; i < cfg->bNumInterfaces && found != 0; i++) {
        const struct libusb_interface *intf = &cfg->interface[i];
        for (int a = 0; a < intf->num_altsetting && found != 0; a++) {
            const struct libusb_interface_descriptor *alt = &intf->altsetting[a];
            for (int e = 0; e < alt->bNumEndpoints; e++) {
                const struct libusb_endpoint_descriptor *ep = &alt->endpoint[e];
                bool is_out  = (ep->bEndpointAddress & LIBUSB_ENDPOINT_IN) == 0;
                bool is_bulk = (ep->bmAttributes & LIBUSB_TRANSFER_TYPE_MASK) == LIBUSB_TRANSFER_TYPE_BULK;
                if (is_out && is_bulk) {
                    *out_ep = ep->bEndpointAddress;
                    found = 0;
                    break;
                }
            }
        }
    }

    libusb_free_config_descriptor(cfg);
    return found;
}

/* Append a 4-byte DisplayLink register write (`0xAF 0x20 <reg> <val>`). */
static uint8_t *emit_reg(uint8_t *p, uint8_t reg, uint8_t val)
{
    *p++ = DL165_MSG_BULK;
    *p++ = DL165_CMD_WRITEREG;
    *p++ = reg;
    *p++ = val;
    return p;
}

/*
 * Encode one scanline (or segment) of little-endian RGB565 pixels into Linux
 * `udl`'s `0xAF 0x6B` (WRITERLX16) format.
 *
 * Each command encodes up to 256 pixels using alternating raw + repeat spans,
 * identical to `udl_compress_hline16()` in Linux `drivers/gpu/drm/udl/udl_transfer.c`.
 */
static size_t encode_line_rlx16(const uint16_t *pixels,
                                uint32_t pixel_count,
                                uint32_t start_byte_addr,
                                uint8_t *out_buf,
                                size_t out_cap)
{
    uint8_t *out = out_buf;
    uint8_t *out_end = out_buf + out_cap;
    uint32_t pos = 0;
    uint32_t dev_addr = start_byte_addr;

    while (pos < pixel_count && (size_t)(out_end - out) >= 16U) {
        uint32_t chunk = pixel_count - pos;
        if (chunk > 256U) {
            chunk = 256U;
        }
        /* Keep worst-case raw output safely inside out_buf. */
        uint32_t max_fit = (uint32_t)((out_end - out - 10) / 2);
        if (chunk > max_fit) {
            chunk = max_fit;
        }
        if (chunk == 0) {
            break;
        }

        uint32_t chunk_end = pos + chunk;

        /* 6-byte RLX16 header: 0xAF, 0x6B, addr2, addr1, addr0, total_pixels */
        *out++ = DL165_MSG_BULK;
        *out++ = DL165_CMD_WRITERLX16;
        *out++ = (uint8_t)((dev_addr >> 16) & 0xFFU);
        *out++ = (uint8_t)((dev_addr >>  8) & 0xFFU);
        *out++ = (uint8_t)((dev_addr >>  0) & 0xFFU);
        *out++ = (uint8_t)(chunk & 0xFFU); /* 256 encodes as 0 */

        /* Emit alternating raw spans and repeat counts until chunk_end. */
        while (pos < chunk_end) {
            /* Reserve 1 byte for raw_count, filled in once we see a run or end. */
            uint8_t *raw_count_ptr = out++;
            uint32_t raw_written = 0;

            while (pos < chunk_end) {
                uint16_t px = pixels[pos++];
                /* Wire format is BIG-ENDIAN RGB565. */
                *out++ = (uint8_t)((px >> 8) & 0xFFU);
                *out++ = (uint8_t)(px & 0xFFU);
                raw_written++;

                /* Check if the next pixel repeats `px`. */
                uint32_t run = 0;
                while (pos < chunk_end && pixels[pos] == px) {
                    pos++;
                    run++;
                }

                if (run > 0) {
                    /* Close raw span and emit repeat_count byte! */
                    *raw_count_ptr = (uint8_t)(raw_written & 0xFFU);
                    *out++ = (uint8_t)(run & 0xFFU);
                    raw_written = 0;
                    break;
                }
            }

            if (raw_written > 0) {
                *raw_count_ptr = (uint8_t)(raw_written & 0xFFU);
            }
        }

        dev_addr += chunk * 2U;
    }

    return (size_t)(out - out_buf);
}

/* Draw a clean animated test pattern with crisp moving bars (great for RLE!). */
static void render_test_frame(uint16_t *fb, uint32_t w, uint32_t h, uint32_t tick)
{
    uint32_t bar_x = (tick * 12U) % w;
    uint32_t bar_y = (tick * 6U) % h;

    for (uint32_t y = 0; y < h; y++) {
        uint16_t *row = &fb[y * w];

        /* Horizontal color bands (compress super well with RLX16!). */
        uint16_t bg;
        if (y < h / 4U) {
            bg = 0x10A4U; /* Deep navy */
        } else if (y < h / 2U) {
            bg = 0x0320U; /* Forest green */
        } else if (y < (3U * h) / 4U) {
            bg = 0x4008U; /* Plum */
        } else {
            bg = 0x2104U; /* Charcoal */
        }

        /* Moving horizontal bright cyan bar. */
        if (y >= bar_y && y < bar_y + 24U) {
            bg = 0x07FFU;
        }

        for (uint32_t x = 0; x < w; x++) {
            uint16_t px = bg;
            /* Moving vertical bright orange bar. */
            if (x >= bar_x && x < bar_x + 32U) {
                px = 0xFC00U;
            }
            /* Crisp white 4-pixel border around the screen edges. */
            if (x < 4U || x >= w - 4U || y < 4U || y >= h - 4U) {
                px = 0xFFFFU;
            }
            row[x] = px;
        }
    }
}

int main(int argc, char **argv)
{
    uint16_t vid = DEFAULT_VID;
    uint16_t pid = DEFAULT_PID;
    uint8_t ep0_recip = LIBUSB_RECIPIENT_DEVICE;
    bool skip_ep0 = false;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--vid") == 0 && i + 1 < argc) {
            vid = (uint16_t)strtoul(argv[++i], NULL, 0);
        } else if (strcmp(argv[i], "--pid") == 0 && i + 1 < argc) {
            pid = (uint16_t)strtoul(argv[++i], NULL, 0);
        } else if (strcmp(argv[i], "--recip-interface") == 0) {
            /* Legacy Linux 3.18 FunctionFS only forwards INTERFACE-targeted vendor EP0 requests. */
            ep0_recip = LIBUSB_RECIPIENT_INTERFACE;
        } else if (strcmp(argv[i], "--skip-ep0") == 0) {
            /* Jump straight to Bulk OUT streaming (tests EP 1 OUT hardware path directly). */
            skip_ep0 = true;
        }
    }

    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);

    libusb_context *usb = NULL;
    if (libusb_init(&usb) != 0) {
        fprintf(stderr, "[host-sim] libusb_init failed\n");
        return 1;
    }

    libusb_device_handle *dev = libusb_open_device_with_vid_pid(usb, vid, pid);
    if (!dev) {
        fprintf(stderr, "[host-sim] Could not open USB device %04x:%04x.\n", vid, pid);
        fprintf(stderr, "[host-sim] Make sure setup_dummy_gadget.sh and dl165d are running.\n");
        libusb_exit(usb);
        return 1;
    }

    if (libusb_claim_interface(dev, 0) != 0) {
        fprintf(stderr, "[host-sim] Failed to claim interface 0 (is udl.ko bound?)\n");
        libusb_close(dev);
        libusb_exit(usb);
        return 1;
    }

    uint8_t bulk_ep = 0;
    if (find_bulk_out_endpoint(libusb_get_device(dev), &bulk_ep) != 0) {
        fprintf(stderr, "[host-sim] No Bulk OUT endpoint found!\n");
        libusb_release_interface(dev, 0);
        libusb_close(dev);
        libusb_exit(usb);
        return 1;
    }
    fprintf(stderr, "[host-sim] Connected to %04x:%04x — using Bulk OUT endpoint 0x%02x\n",
            vid, pid, bulk_ep);

    uint32_t width = 1280;
    uint32_t height = 800;
    int rc = 0;

    if (!skip_ep0) {
        /* Step 1: Send the exact 16-byte Linux `udl` standard channel handshake (EP0 0x12). */
        static const uint8_t std_channel[16] = {
            0x57, 0xCD, 0xDC, 0xA7, 0x1C, 0x88, 0x5E, 0x15,
            0x60, 0xFE, 0xC6, 0x97, 0x16, 0x3D, 0x47, 0xF2
        };
        rc = libusb_control_transfer(dev,
                                     (uint8_t)(LIBUSB_ENDPOINT_OUT | LIBUSB_REQUEST_TYPE_VENDOR | ep0_recip),
                                     DL165_USB_REQ_SELECT_CHANNEL, 0, 0,
                                     (unsigned char *)std_channel, sizeof(std_channel), 1000);
        if (rc < 0) {
            fprintf(stderr, "[host-sim] Channel select 0x12 failed: %s\n", libusb_error_name(rc));
            return 1;
        }
        fprintf(stderr, "[host-sim] EP0 channel select (0x12) OK!\n");

        /* Step 2: Read 128-byte EDID one byte at a time, identically to Linux `udl_edid.c`. */
        uint8_t edid[DL165_EDID_SIZE];
        for (uint16_t i = 0; i < DL165_EDID_SIZE; i++) {
            uint8_t reply[2] = {0, 0};
            uint16_t edid_index = (ep0_recip == LIBUSB_RECIPIENT_INTERFACE) ? 0x0000U : 0x00A1U;
            rc = libusb_control_transfer(dev,
                                         (uint8_t)(LIBUSB_ENDPOINT_IN | LIBUSB_REQUEST_TYPE_VENDOR | ep0_recip),
                                         DL165_USB_REQ_EDID_READ, (uint16_t)(i << 8), edid_index,
                                         reply, sizeof(reply), 1000);
            if (rc < 2) {
                fprintf(stderr, "[host-sim] EDID byte %u read failed: %d\n", i, rc);
                return 1;
            }
            edid[i] = reply[1];
        }

        if (!dl165_edid_validate(edid)) {
            fprintf(stderr, "[host-sim] Received EDID failed checksum validation!\n");
            return 1;
        }
        width  = (uint32_t)(edid[56] | (((uint32_t)(edid[58] >> 4)) << 8));
        height = (uint32_t)(edid[59] | (((uint32_t)(edid[61] >> 4)) << 8));
        fprintf(stderr, "[host-sim] EP0 EDID read OK! Preferred mode: %ux%u\n", width, height);
    } else {
        fprintf(stderr, "[host-sim] Skipping EP0; streaming %ux%u directly to Bulk OUT 0x%02x...\n",
                width, height, bulk_ep);
    }

    /* Step 3: Send DisplayLink modeset bulk registers (`0xAF 0x20 ...`). */
    uint8_t mode_buf[64];
    uint8_t *p = mode_buf;
    p = emit_reg(p, DL165_REG_VIDREG_LOCK,  0xFF);
    p = emit_reg(p, DL165_REG_COLORDEPTH,   0x00);
    p = emit_reg(p, DL165_REG_BASE16_ADDR2, 0x00);
    p = emit_reg(p, DL165_REG_BASE16_ADDR1, 0x00);
    p = emit_reg(p, DL165_REG_BASE16_ADDR0, 0x00);
    p = emit_reg(p, DL165_REG_HPIXELS_HI,   (uint8_t)((width >> 8) & 0xFFU));
    p = emit_reg(p, DL165_REG_HPIXELS_LO,   (uint8_t)(width & 0xFFU));
    p = emit_reg(p, DL165_REG_VPIXELS_HI,   (uint8_t)((height >> 8) & 0xFFU));
    p = emit_reg(p, DL165_REG_VPIXELS_LO,   (uint8_t)(height & 0xFFU));
    p = emit_reg(p, DL165_REG_BLANKMODE,    0x00);
    p = emit_reg(p, DL165_REG_VIDREG_LOCK,  0x00);
    *p++ = DL165_MSG_BULK;

    int transferred = 0;
    rc = libusb_bulk_transfer(dev, bulk_ep, mode_buf, (int)(p - mode_buf), &transferred, 1000);
    if (rc != 0) {
        fprintf(stderr, "[host-sim] Modeset bulk transfer failed: %s\n", libusb_error_name(rc));
        return 1;
    }
    fprintf(stderr, "[host-sim] Modeset %ux%u sent! Streaming RLX16 frames over USB (Ctrl+C to stop)...\n",
            width, height);

    /* Step 4: Stream live RLX16-encoded frames over Bulk OUT at ~30 fps. */
    uint16_t *fb = calloc((size_t)width * (size_t)height, sizeof(uint16_t));
    const size_t cmd_cap = 512U * 1024U;
    uint8_t *cmd_buf = malloc(cmd_cap);
    if (!fb || !cmd_buf) {
        fprintf(stderr, "[host-sim] Out of memory\n");
        return 1;
    }

    uint32_t tick = 0;
    uint32_t fps_frames = 0;
    uint64_t fps_bytes = 0;
    uint64_t last_log = monotonic_ms();

    while (g_running) {
        uint64_t t0 = monotonic_ms();
        render_test_frame(fb, width, height, tick++);

        size_t buf_used = 0;
        for (uint32_t y = 0; y < height && g_running; y++) {
            uint32_t line_addr = y * width * 2U;
            size_t space = cmd_cap - buf_used;
            if (space < (size_t)width * 3U) {
                rc = libusb_bulk_transfer(dev, bulk_ep, cmd_buf, (int)buf_used, &transferred, 1000);
                if (rc != 0) {
                    fprintf(stderr, "[host-sim] Bulk error: %s\n", libusb_error_name(rc));
                    g_running = 0;
                    break;
                }
                fps_bytes += (uint64_t)transferred;
                buf_used = 0;
            }
            buf_used += encode_line_rlx16(&fb[y * width], width, line_addr,
                                          cmd_buf + buf_used, cmd_cap - buf_used);
        }

        if (buf_used > 0 && g_running) {
            rc = libusb_bulk_transfer(dev, bulk_ep, cmd_buf, (int)buf_used, &transferred, 1000);
            if (rc != 0) {
                fprintf(stderr, "[host-sim] Bulk error: %s\n", libusb_error_name(rc));
                break;
            }
            fps_bytes += (uint64_t)transferred;
        }

        fps_frames++;
        uint64_t now = monotonic_ms();
        if (now - last_log >= 1000ULL) {
            double mbps = (double)fps_bytes / (1024.0 * 1024.0);
            fprintf(stderr, "[host-sim] %u fps | USB bulk: %.2f MiB/s (raw equiv: %.1f MiB/s)\n",
                    fps_frames, mbps,
                    ((double)fps_frames * width * height * 2.0) / (1024.0 * 1024.0));
            fps_frames = 0;
            fps_bytes = 0;
            last_log = now;
        }

        /* Pace to ~30 fps so CPU stays light. */
        uint64_t elapsed = monotonic_ms() - t0;
        if (elapsed < 33ULL) {
            struct timespec ts = {0, (long)((33ULL - elapsed) * 1000000ULL)};
            nanosleep(&ts, NULL);
        }
    }

    free(cmd_buf);
    free(fb);
    libusb_release_interface(dev, 0);
    libusb_close(dev);
    libusb_exit(usb);
    return 0;
}
