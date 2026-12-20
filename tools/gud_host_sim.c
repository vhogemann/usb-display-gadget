/*
 * gud_host_sim.c — Host-side GUD (Generic USB Display) USB test sender.
 *
 * Speaks the exact mainline Linux 5.13+ `drm_gud` EP0 + Bulk OUT protocol over
 * `libusb-1.0`, auto-discovering whichever Bulk OUT endpoint the gadget exposes
 * (works over both `dummy_hcd` EP 2 OUT and real hardware EP 1 OUT).
 *
 * Usage:
 *   sudo ./build/gud-host-sim [--vid 1d6b] [--pid 0166] [--lz4] [--fps 30]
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

#include "edid.h"
#include "gud_proto.h"

#define DEFAULT_VID 0x1D6BU
#define DEFAULT_PID 0x0166U

#define GUD_REQ_TYPE_IN  0xC1U
#define GUD_REQ_TYPE_OUT 0x41U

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

static void put_le16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xFFU);
    p[1] = (uint8_t)((v >> 8) & 0xFFU);
}

static void put_le32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFFU);
    p[1] = (uint8_t)((v >> 8) & 0xFFU);
    p[2] = (uint8_t)((v >> 16) & 0xFFU);
    p[3] = (uint8_t)((v >> 24) & 0xFFU);
}

static uint16_t get_le16(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t get_le32(const uint8_t *p)
{
    return ((uint32_t)p[0]) |
           ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

/*
 * Minimal raw LZ4 block encoder (RLE runs on 2-byte RGB565 pixels + literals)
 * so `--lz4` can test real compressed GUD transfers with zero external deps.
 */
static size_t emit_len_ext(uint8_t *out, size_t extra)
{
    size_t n = 0U;
    while (extra >= 255U) {
        out[n++] = 255U;
        extra -= 255U;
    }
    out[n++] = (uint8_t)extra;
    return n;
}

static size_t lz4_compress_rgb565_simple(const uint8_t *src, size_t src_len,
                                         uint8_t *dst, size_t dst_cap)
{
    if (src_len == 0U || dst_cap < src_len + 16U) {
        return 0U;
    }

    size_t pos = 0U;
    size_t out = 0U;
    size_t lit_start = 0U;

    while (pos + 6U <= src_len) {
        /* Detect a repeated 2-byte RGB565 pixel run (>= 6 bytes => 2-byte seed + 4-byte match). */
        uint8_t b0 = src[pos];
        uint8_t b1 = src[pos + 1U];
        if (src[pos + 2U] == b0 && src[pos + 3U] == b1 &&
            src[pos + 4U] == b0 && src[pos + 5U] == b1) {
            size_t run_end = pos + 6U;
            while (run_end + 1U < src_len &&
                   src[run_end] == b0 && src[run_end + 1U] == b1) {
                run_end += 2U;
            }
            /* Include the 2-byte pixel seed in the literals preceding the match. */
            size_t lit_end = pos + 2U;
            size_t lit_len = lit_end - lit_start;
            size_t match_len = run_end - lit_end;
            if (match_len >= 4U) {
                size_t match_code = match_len - 4U;
                uint8_t token = (uint8_t)((((lit_len >= 15U) ? 15U : lit_len) << 4) |
                                          ((match_code >= 15U) ? 15U : match_code));
                if (out + 1U + (lit_len / 255U + 2U) + lit_len + 2U +
                        (match_code / 255U + 2U) >= dst_cap) {
                    return 0U;
                }
                dst[out++] = token;
                if (lit_len >= 15U) {
                    out += emit_len_ext(&dst[out], lit_len - 15U);
                }
                memcpy(&dst[out], &src[lit_start], lit_len);
                out += lit_len;
                put_le16(&dst[out], 2U); /* repeat previous RGB565 pixel */
                out += 2U;
                if (match_code >= 15U) {
                    out += emit_len_ext(&dst[out], match_code - 15U);
                }
                pos = run_end;
                lit_start = run_end;
                continue;
            }
        }
        pos += 2U;
    }

    /* Emit remaining bytes as final literals sequence. */
    size_t tail_len = src_len - lit_start;
    if (tail_len > 0U) {
        uint8_t token = (uint8_t)(((tail_len >= 15U) ? 15U : tail_len) << 4);
        if (out + 1U + (tail_len / 255U + 2U) + tail_len > dst_cap) {
            return 0U;
        }
        dst[out++] = token;
        if (tail_len >= 15U) {
            out += emit_len_ext(&dst[out], tail_len - 15U);
        }
        memcpy(&dst[out], &src[lit_start], tail_len);
        out += tail_len;
    }
    return out;
}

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
                bool is_out = (ep->bEndpointAddress & LIBUSB_ENDPOINT_IN) == 0;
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

static int gud_get_status(libusb_device_handle *h)
{
    uint8_t st = 0xFFU;
    int rc = libusb_control_transfer(h, GUD_REQ_TYPE_IN, GUD_REQ_GET_STATUS,
                                     0U, 0U, &st, 1U, 1000U);
    if (rc != 1) {
        return -1;
    }
    return (int)st;
}

static int gud_set_and_check(libusb_device_handle *h, uint8_t req,
                             uint16_t val, uint8_t *data, uint16_t len)
{
    int rc = libusb_control_transfer(h, GUD_REQ_TYPE_OUT, req,
                                     val, 0U, data, len, 1000U);
    if (rc < 0) {
        fprintf(stderr, "[gud-sim] SET req 0x%02x failed: %s\n",
                req, libusb_error_name(rc));
        return -1;
    }
    int st = gud_get_status(h);
    if (st != (int)GUD_STATUS_OK) {
        fprintf(stderr, "[gud-sim] SET req 0x%02x status=%d\n", req, st);
        return -1;
    }
    return 0;
}

static void render_test_frame(uint16_t *fb, uint32_t w, uint32_t h, uint32_t tick)
{
    uint32_t bar_x = (tick * 12U) % w;
    for (uint32_t y = 0U; y < h; y++) {
        /* Horizontal color bands compress nicely with LZ4 RLE. */
        uint16_t band_color = (uint16_t)(((y / 40U) * 3U << 11) |
                                         (((y / 20U) & 0x3FU) << 5) |
                                         (((y / 32U) + (tick / 4U)) & 0x1FU));
        for (uint32_t x = 0U; x < w; x++) {
            if (x >= bar_x && x < bar_x + 48U) {
                fb[y * w + x] = 0xFFFFU;
            } else {
                fb[y * w + x] = band_color;
            }
        }
    }
}

int main(int argc, char **argv)
{
    uint16_t vid = DEFAULT_VID;
    uint16_t pid = DEFAULT_PID;
    bool use_lz4 = false;
    int target_fps = 30;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--vid") == 0 && i + 1 < argc) {
            vid = (uint16_t)strtoul(argv[++i], NULL, 16);
        } else if (strcmp(argv[i], "--pid") == 0 && i + 1 < argc) {
            pid = (uint16_t)strtoul(argv[++i], NULL, 16);
        } else if (strcmp(argv[i], "--lz4") == 0) {
            use_lz4 = true;
        } else if (strcmp(argv[i], "--fps") == 0 && i + 1 < argc) {
            target_fps = atoi(argv[++i]);
            if (target_fps < 1) target_fps = 1;
            if (target_fps > 60) target_fps = 60;
        } else {
            fprintf(stderr, "Usage: %s [--vid HEX] [--pid HEX] [--lz4] [--fps N]\n", argv[0]);
            return 1;
        }
    }

    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);

    if (libusb_init(NULL) != 0) {
        fprintf(stderr, "[gud-sim] libusb_init failed\n");
        return 1;
    }

    libusb_device_handle *h = libusb_open_device_with_vid_pid(NULL, vid, pid);
    if (!h) {
        fprintf(stderr, "[gud-sim] Device %04x:%04x not found.\n", vid, pid);
        libusb_exit(NULL);
        return 1;
    }

    uint8_t ep_out = 0U;
    if (find_bulk_out_endpoint(libusb_get_device(h), &ep_out) != 0) {
        fprintf(stderr, "[gud-sim] No Bulk OUT endpoint found.\n");
        libusb_close(h);
        libusb_exit(NULL);
        return 1;
    }
    if (libusb_claim_interface(h, 0) != 0) {
        fprintf(stderr, "[gud-sim] Failed to claim interface 0.\n");
        libusb_close(h);
        libusb_exit(NULL);
        return 1;
    }
    printf("[gud-sim] Connected to %04x:%04x (Bulk OUT EP = 0x%02x, LZ4=%s)\n",
           vid, pid, ep_out, use_lz4 ? "on" : "off");

    uint8_t buf[512];
    int rc = libusb_control_transfer(h, GUD_REQ_TYPE_IN, GUD_REQ_GET_DESCRIPTOR,
                                     0U, 0U, buf, GUD_DESCRIPTOR_SIZE, 1000U);
    if (rc != (int)GUD_DESCRIPTOR_SIZE || get_le32(&buf[0]) != GUD_DISPLAY_MAGIC) {
        fprintf(stderr, "[gud-sim] GET_DESCRIPTOR failed (rc=%d)\n", rc);
        goto cleanup;
    }
    printf("[gud-sim] Descriptor OK: v%u flags=0x%x comp=0x%x max_buf=%u (%u..%ux%u..%u)\n",
           buf[4], get_le32(&buf[5]), buf[9], get_le32(&buf[10]),
           get_le32(&buf[14]), get_le32(&buf[18]),
           get_le32(&buf[22]), get_le32(&buf[26]));

    rc = libusb_control_transfer(h, GUD_REQ_TYPE_IN, GUD_REQ_GET_FORMATS,
                                 0U, 0U, buf, 32U, 1000U);
    printf("[gud-sim] Formats (%d): 0x%02x\n", rc, (rc > 0) ? buf[0] : 0U);

    rc = libusb_control_transfer(h, GUD_REQ_TYPE_IN, GUD_REQ_GET_PROPERTIES,
                                 0U, 0U, buf, 320U, 1000U);
    printf("[gud-sim] Properties: %d bytes\n", rc);

    rc = libusb_control_transfer(h, GUD_REQ_TYPE_IN, GUD_REQ_GET_CONNECTORS,
                                 0U, 0U, buf, 160U, 1000U);
    printf("[gud-sim] Connectors: %d bytes (type=%u)\n", rc, (rc > 0) ? buf[0] : 0U);

    rc = libusb_control_transfer(h, GUD_REQ_TYPE_IN, GUD_REQ_GET_CONNECTOR_STATUS,
                                 0U, 0U, buf, 1U, 1000U);
    printf("[gud-sim] Connector status: %u\n", (rc == 1) ? buf[0] : 0U);

    rc = libusb_control_transfer(h, GUD_REQ_TYPE_IN, GUD_REQ_GET_CONNECTOR_MODES,
                                 0U, 0U, buf, sizeof(buf), 1000U);
    if (rc < (int)GUD_DISPLAY_MODE_SIZE) {
        fprintf(stderr, "[gud-sim] GET_CONNECTOR_MODES failed (rc=%d)\n", rc);
        goto cleanup;
    }
    uint32_t width = get_le16(&buf[4]);
    uint32_t height = get_le16(&buf[12]);
    printf("[gud-sim] Preferred mode: %ux%u\n", width, height);

    rc = libusb_control_transfer(h, GUD_REQ_TYPE_IN, GUD_REQ_GET_CONNECTOR_EDID,
                                 0U, 0U, buf, DL165_EDID_SIZE, 1000U);
    printf("[gud-sim] EDID: %d bytes (valid=%d)\n",
           rc, (rc == DL165_EDID_SIZE) ? dl165_edid_validate(buf) : 0);

    /* Commit preferred mode & enable controller + display. */
    uint8_t state[GUD_STATE_BASE_SIZE];
    memset(state, 0, sizeof(state));
    memcpy(&state[0], &buf[0], 0U); /* keep clean zeroed header, set active sizes below */
    put_le16(&state[4], (uint16_t)width);
    put_le16(&state[12], (uint16_t)height);
    state[24] = GUD_PIXEL_FORMAT_RGB565;
    state[25] = 0U;

    if (gud_set_and_check(h, GUD_REQ_SET_STATE_CHECK, 0U, state, sizeof(state)) != 0) goto cleanup;
    if (gud_set_and_check(h, GUD_REQ_SET_STATE_COMMIT, 0U, NULL, 0U) != 0) goto cleanup;
    uint8_t one = 1U;
    if (gud_set_and_check(h, GUD_REQ_SET_CONTROLLER_ENABLE, 0U, &one, 1U) != 0) goto cleanup;
    if (gud_set_and_check(h, GUD_REQ_SET_DISPLAY_ENABLE, 0U, &one, 1U) != 0) goto cleanup;

    size_t raw_bytes = (size_t)width * (size_t)height * 2U;
    uint16_t *fb = malloc(raw_bytes);
    size_t comp_cap = raw_bytes + raw_bytes / 16U + 1024U;
    uint8_t *comp = malloc(comp_cap);
    if (!fb || !comp) {
        free(fb);
        free(comp);
        goto cleanup;
    }

    uint32_t tick = 0U;
    uint32_t frames = 0U;
    uint64_t bytes_sent = 0U;
    uint64_t stat_ms = monotonic_ms();
    long frame_ns = 1000000000L / target_fps;

    printf("[gud-sim] Streaming %ux%u RGB565 frames (%d fps target). Ctrl+C to stop.\n",
           width, height, target_fps);
    while (g_running) {
        render_test_frame(fb, width, height, tick++);

        uint8_t *wire = (uint8_t *)fb;
        uint32_t wire_len = (uint32_t)raw_bytes;
        uint8_t comp_flag = 0U;
        uint32_t comp_len = 0U;

        if (use_lz4) {
            size_t cl = lz4_compress_rgb565_simple((const uint8_t *)fb, raw_bytes, comp, comp_cap);
            if (cl > 0U && cl < raw_bytes) {
                wire = comp;
                wire_len = (uint32_t)cl;
                comp_len = (uint32_t)cl;
                comp_flag = GUD_COMPRESSION_LZ4;
            }
        }

        uint8_t sbuf[GUD_SET_BUFFER_SIZE];
        put_le32(&sbuf[0], 0U);
        put_le32(&sbuf[4], 0U);
        put_le32(&sbuf[8], width);
        put_le32(&sbuf[12], height);
        put_le32(&sbuf[16], (uint32_t)raw_bytes);
        sbuf[20] = comp_flag;
        put_le32(&sbuf[21], comp_len);

        if (gud_set_and_check(h, GUD_REQ_SET_BUFFER, 0U, sbuf, sizeof(sbuf)) != 0) {
            break;
        }
        int transferred = 0;
        rc = libusb_bulk_transfer(h, ep_out, wire, (int)wire_len, &transferred, 2000U);
        if (rc != 0) {
            fprintf(stderr, "[gud-sim] Bulk transfer failed: %s\n", libusb_error_name(rc));
            break;
        }
        bytes_sent += (uint64_t)transferred;
        frames++;

        uint64_t now = monotonic_ms();
        if (now - stat_ms >= 1000ULL) {
            printf("[gud-sim] %u fps  %.2f MiB/s (%s)\n",
                   frames, (double)bytes_sent / (1024.0 * 1024.0),
                   comp_flag ? "LZ4" : "raw");
            frames = 0U;
            bytes_sent = 0U;
            stat_ms = now;
        }

        struct timespec ts = { 0, frame_ns };
        nanosleep(&ts, NULL);
    }

    free(comp);
    free(fb);

cleanup:
    libusb_release_interface(h, 0);
    libusb_close(h);
    libusb_exit(NULL);
    return 0;
}
