/*
 * dl165_wire.c — Pure ISO C11 DisplayLink DL-1x5 wire encoder & EDID parser.
 */

#include "dl165_wire.h"

#include <stdlib.h>
#include <string.h>

/* Protocol framing bytes (matching Linux udl_proto.h and core/dl165_proto.h). */
#define DL165_MSG_BULK          0xAFU
#define DL165_CMD_WRITEREG      0x20U
#define DL165_CMD_WRITECOPY16   0x6AU
#define DL165_CMD_WRITERLX16    0x6BU

/* Number of unchanged pixels absorbed inside a single WRITERLX16 span. */
#define DL165_DIFF_GAP          6U

/* Worst-case encoded size of one <=256-pixel WRITERLX16 command (6 hdr + 1 cnt + 512 px + pad). */
#define DL165_MAX_CMD_BYTES     530U

/* Minimum consecutive identical pixels required to switch from raw to RLE repeat. */
#define DL165_MIN_RLE_RUN       3U

static const char *const DL165_DEFAULT_NAME = "DL165-Display";

uint16_t dl165_lfsr16(uint16_t actual_count)
{
    uint32_t lv = 0xFFFFU;
    while (actual_count--) {
        lv = ((lv << 1) |
              (((lv >> 15) ^ (lv >> 4) ^ (lv >> 2) ^ (lv >> 1)) & 1U)) & 0xFFFFU;
    }
    return (uint16_t)lv;
}

static bool edid_checksum_valid(const uint8_t edid[128])
{
    static const uint8_t vesa_header[8] = {
        0x00U, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0x00U
    };
    if (memcmp(edid, vesa_header, sizeof(vesa_header)) != 0) {
        return false;
    }

    uint32_t sum = 0U;
    for (size_t i = 0; i < 128U; i++) {
        sum += edid[i];
    }
    return (sum & 0xFFU) == 0U;
}

static void parse_monitor_name(const uint8_t edid[128], char out[14])
{
    static const size_t desc_offsets[4] = { 54U, 72U, 90U, 108U };
    for (size_t i = 0; i < 4U; i++) {
        const uint8_t *d = &edid[desc_offsets[i]];
        if (d[0] == 0x00U && d[1] == 0x00U && d[2] == 0x00U &&
            d[3] == 0xFCU && d[4] == 0x00U) {
            size_t len = 0U;
            for (size_t j = 0; j < 13U; j++) {
                uint8_t ch = d[5U + j];
                if (ch == 0x0AU || ch == 0x00U) {
                    break;
                }
                if (ch >= 0x20U && ch <= 0x7EU) {
                    out[len++] = (char)ch;
                }
            }
            while (len > 0U && out[len - 1U] == ' ') {
                len--;
            }
            if (len > 0U) {
                out[len] = '\0';
                return;
            }
        }
    }

    size_t def_len = strlen(DL165_DEFAULT_NAME);
    if (def_len > 13U) {
        def_len = 13U;
    }
    memcpy(out, DL165_DEFAULT_NAME, def_len);
    out[def_len] = '\0';
}

int dl165_edid_parse_mode(const uint8_t edid[128], dl165_mode_t *out)
{
    if (!edid || !out) {
        return -1;
    }
    if (!edid_checksum_valid(edid)) {
        return -1;
    }

    const uint8_t *dtd = &edid[54];
    uint16_t pclk_10khz = (uint16_t)((uint16_t)dtd[0] | ((uint16_t)dtd[1] << 8));
    if (pclk_10khz == 0U) {
        return -1;
    }

    uint16_t h_active = (uint16_t)((uint16_t)dtd[2] | ((uint16_t)(dtd[4] & 0xF0U) << 4));
    uint16_t h_blank  = (uint16_t)((uint16_t)dtd[3] | ((uint16_t)(dtd[4] & 0x0FU) << 8));
    uint16_t v_active = (uint16_t)((uint16_t)dtd[5] | ((uint16_t)(dtd[7] & 0xF0U) << 4));
    uint16_t v_blank  = (uint16_t)((uint16_t)dtd[6] | ((uint16_t)(dtd[7] & 0x0FU) << 8));

    if (h_active < 320U || h_active > 2048U ||
        v_active < 240U || v_active > 2048U ||
        h_blank == 0U || v_blank == 0U) {
        return -1;
    }

    uint16_t h_fp = (uint16_t)((uint16_t)dtd[8]  | ((uint16_t)(dtd[11] & 0xC0U) << 2));
    uint16_t h_sw = (uint16_t)((uint16_t)dtd[9]  | ((uint16_t)(dtd[11] & 0x30U) << 4));
    uint16_t v_fp = (uint16_t)(((uint16_t)(dtd[10] >> 4) & 0x0FU) | ((uint16_t)(dtd[11] & 0x0CU) << 2));
    uint16_t v_sw = (uint16_t)(((uint16_t)dtd[10] & 0x0FU)        | ((uint16_t)(dtd[11] & 0x03U) << 4));

    uint32_t htotal = (uint32_t)h_active + (uint32_t)h_blank;
    uint32_t vtotal = (uint32_t)v_active + (uint32_t)v_blank;
    uint32_t hsync_start = (uint32_t)h_active + (uint32_t)h_fp;
    uint32_t hsync_end   = hsync_start + (uint32_t)h_sw;
    uint32_t vsync_start = (uint32_t)v_active + (uint32_t)v_fp;
    uint32_t vsync_end   = vsync_start + (uint32_t)v_sw;

    if (htotal > 0xFFFFU || vtotal > 0xFFFFU ||
        hsync_end > htotal || vsync_end > vtotal) {
        return -1;
    }

    uint32_t clock_khz = (uint32_t)pclk_10khz * 10U;
    uint64_t denom = (uint64_t)htotal * (uint64_t)vtotal;
    uint64_t hz = ((uint64_t)clock_khz * 1000ULL + denom / 2ULL) / denom;
    if (hz < 24ULL) {
        hz = 24ULL;
    } else if (hz > 75ULL) {
        hz = 75ULL;
    }

    uint16_t width_mm  = (uint16_t)((uint16_t)dtd[12] | ((uint16_t)(dtd[14] & 0xF0U) << 4));
    uint16_t height_mm = (uint16_t)((uint16_t)dtd[13] | ((uint16_t)(dtd[14] & 0x0FU) << 8));
    if (width_mm == 0U || height_mm == 0U) {
        if (edid[21] != 0U && edid[22] != 0U) {
            width_mm  = (uint16_t)edid[21] * 10U;
            height_mm = (uint16_t)edid[22] * 10U;
        } else {
            bool portrait = (v_active > h_active);
            width_mm  = portrait ? 136U : 217U;
            height_mm = portrait ? 217U : 136U;
        }
    }

    memset(out, 0, sizeof(*out));
    out->width       = h_active;
    out->height      = v_active;
    out->refresh_hz  = (uint8_t)hz;
    out->clock_khz   = clock_khz;
    out->htotal      = (uint16_t)htotal;
    out->hsync_start = (uint16_t)hsync_start;
    out->hsync_end   = (uint16_t)hsync_end;
    out->vtotal      = (uint16_t)vtotal;
    out->vsync_start = (uint16_t)vsync_start;
    out->vsync_end   = (uint16_t)vsync_end;
    out->width_mm    = width_mm;
    out->height_mm   = height_mm;
    parse_monitor_name(edid, out->monitor_name);
    return 0;
}

void dl165_mode_make_fallback(uint16_t width, uint16_t height,
                              uint8_t refresh_hz, dl165_mode_t *out)
{
    if (!out) {
        return;
    }

    const uint16_t h_blank = 160U;
    const uint16_t h_fp    = 48U;
    const uint16_t h_sw    = 32U;
    const uint16_t v_blank = 35U;
    const uint16_t v_fp    = 3U;
    const uint16_t v_sw    = 6U;

    uint16_t htotal = (uint16_t)(width + h_blank);
    uint16_t vtotal = (uint16_t)(height + v_blank);
    bool portrait = (height > width);

    memset(out, 0, sizeof(*out));
    out->width       = width;
    out->height      = height;
    out->refresh_hz  = refresh_hz;
    out->clock_khz   = ((uint32_t)htotal * (uint32_t)vtotal * (uint32_t)refresh_hz) / 1000U;
    out->htotal      = htotal;
    out->hsync_start = (uint16_t)(width + h_fp);
    out->hsync_end   = (uint16_t)(width + h_fp + h_sw);
    out->vtotal      = vtotal;
    out->vsync_start = (uint16_t)(height + v_fp);
    out->vsync_end   = (uint16_t)(height + v_fp + v_sw);
    out->width_mm    = portrait ? 136U : 217U;
    out->height_mm   = portrait ? 217U : 136U;
    size_t len = strlen(DL165_DEFAULT_NAME);
    memcpy(out->monitor_name, DL165_DEFAULT_NAME, len);
    out->monitor_name[len] = '\0';
}

typedef struct {
    uint8_t *buf;
    size_t   cap;
    size_t   len;
    bool     overflow;
} wire_writer_t;

static void write_byte(wire_writer_t *w, uint8_t v)
{
    if (w->len >= w->cap) {
        w->overflow = true;
        return;
    }
    w->buf[w->len++] = v;
}

static void write_reg(wire_writer_t *w, uint8_t reg, uint8_t val)
{
    write_byte(w, DL165_MSG_BULK);
    write_byte(w, DL165_CMD_WRITEREG);
    write_byte(w, reg);
    write_byte(w, val);
}

static void write_reg_be16(wire_writer_t *w, uint8_t reg, uint16_t val)
{
    write_reg(w, reg, (uint8_t)((val >> 8) & 0xFFU));
    write_reg(w, (uint8_t)(reg + 1U), (uint8_t)(val & 0xFFU));
}

static void write_reg_le16(wire_writer_t *w, uint8_t reg, uint16_t val)
{
    write_reg(w, reg, (uint8_t)(val & 0xFFU));
    write_reg(w, (uint8_t)(reg + 1U), (uint8_t)((val >> 8) & 0xFFU));
}

size_t dl165_wire_build_modeset(const dl165_mode_t *mode,
                                uint8_t *out, size_t cap)
{
    if (!mode || !out || cap == 0U) {
        return 0U;
    }

    wire_writer_t w = { out, cap, 0U, false };
    uint32_t stride_bytes = (uint32_t)mode->width * 2U;

    uint16_t reg01 = (uint16_t)(mode->htotal - mode->hsync_start);
    uint16_t reg03 = (uint16_t)(reg01 + mode->width);
    uint16_t reg05 = (uint16_t)(mode->vtotal - mode->vsync_start);
    uint16_t reg07 = (uint16_t)(reg05 + mode->height);
    uint16_t xend  = (uint16_t)(mode->htotal > 0U ? mode->htotal - 1U : 0U);
    uint16_t hsync_len = (uint16_t)(mode->hsync_end - mode->hsync_start + 1U);
    uint16_t vsync_len = (uint16_t)(mode->vsync_end - mode->vsync_start);
    uint16_t pclk_5khz = (uint16_t)(mode->clock_khz / 5U);

    /* Unlock video registers before updating mode timing. */
    write_reg(&w, 0xFFU, 0x00U);

    /* 16bpp RGB565 base address and stride. */
    write_reg(&w, 0x00U, 0x00U);
    write_reg(&w, 0x20U, 0x00U);
    write_reg(&w, 0x21U, 0x00U);
    write_reg(&w, 0x22U, 0x00U);
    write_reg(&w, 0x23U, (uint8_t)((stride_bytes >> 16) & 0xFFU));
    write_reg(&w, 0x24U, (uint8_t)((stride_bytes >> 8) & 0xFFU));
    write_reg(&w, 0x25U, (uint8_t)(stride_bytes & 0xFFU));
    write_reg(&w, 0x26U, 0x55U);
    write_reg(&w, 0x27U, 0x55U);
    write_reg(&w, 0x28U, 0x55U);

    /* LFSR16-encoded horizontal & vertical timing registers (big-endian). */
    write_reg_be16(&w, 0x01U, dl165_lfsr16(reg01));       /* XDISPLAYSTART */
    write_reg_be16(&w, 0x03U, dl165_lfsr16(reg03));       /* XDISPLAYEND */
    write_reg_be16(&w, 0x05U, dl165_lfsr16(reg05));       /* YDISPLAYSTART */
    write_reg_be16(&w, 0x07U, dl165_lfsr16(reg07));       /* YDISPLAYEND */
    write_reg_be16(&w, 0x09U, dl165_lfsr16(xend));        /* XENDCOUNT */
    write_reg_be16(&w, 0x0BU, dl165_lfsr16(1U));          /* HSYNCSTART */
    write_reg_be16(&w, 0x0DU, dl165_lfsr16(hsync_len));   /* HSYNCEND */
    write_reg_be16(&w, 0x0FU, mode->width);               /* HPIXELS (raw BE16) */
    write_reg_be16(&w, 0x11U, dl165_lfsr16(mode->vtotal));/* YENDCOUNT */
    write_reg_be16(&w, 0x13U, dl165_lfsr16(0U));          /* VSYNCSTART */
    write_reg_be16(&w, 0x15U, dl165_lfsr16(vsync_len));   /* VSYNCEND */
    write_reg_be16(&w, 0x17U, mode->height);              /* VPIXELS (raw BE16) */

    /* Pixel clock in 5 kHz units (little-endian, matching udl_modeset.c). */
    write_reg_le16(&w, 0x1BU, pclk_5khz);

    /* Unblank display and lock/commit registers. */
    write_reg(&w, 0x1FU, 0x00U);
    write_reg(&w, 0xFFU, 0xFFU);

    /*
     * Dummy 1-pixel WRITECOPY16 (dst=0, count=1, src=0).
     * Real DL-1x5 ASICs require one render command after modeset commit
     * before enabling scanout.
     */
    write_byte(&w, DL165_MSG_BULK);
    write_byte(&w, DL165_CMD_WRITECOPY16);
    write_byte(&w, 0x00U);
    write_byte(&w, 0x00U);
    write_byte(&w, 0x00U);
    write_byte(&w, 0x01U);
    write_byte(&w, 0x00U);
    write_byte(&w, 0x00U);
    write_byte(&w, 0x00U);

    /* Trailing sync byte. */
    write_byte(&w, DL165_MSG_BULK);

    return w.overflow ? 0U : w.len;
}

size_t dl165_wire_build_blank(bool blank, uint8_t *out, size_t cap)
{
    if (!out || cap == 0U) {
        return 0U;
    }

    wire_writer_t w = { out, cap, 0U, false };
    write_reg(&w, 0xFFU, 0x00U);
    write_reg(&w, 0x1FU, blank ? 0x01U : 0x00U);
    write_reg(&w, 0xFFU, 0xFFU);
    write_byte(&w, DL165_MSG_BULK);

    return w.overflow ? 0U : w.len;
}

static inline uint16_t bgra_to_rgb565(const uint8_t *p)
{
    uint16_t b = (uint16_t)(p[0] >> 3);
    uint16_t g = (uint16_t)(p[1] >> 2);
    uint16_t r = (uint16_t)(p[2] >> 3);
    return (uint16_t)((r << 11) | (g << 5) | b);
}

int dl165_encoder_init(dl165_encoder_t *enc, uint32_t width, uint32_t height)
{
    if (!enc || width < 1U || width > 2048U || height < 1U || height > 2048U) {
        return -1;
    }

    memset(enc, 0, sizeof(*enc));
    size_t pixel_count = (size_t)width * (size_t)height;
    enc->shadow = (uint16_t *)calloc(pixel_count, sizeof(uint16_t));
    enc->buf    = (uint8_t *)malloc(DL165_WIRE_CHUNK_SIZE);
    if (!enc->shadow || !enc->buf) {
        free(enc->shadow);
        free(enc->buf);
        memset(enc, 0, sizeof(*enc));
        return -1;
    }

    enc->width      = width;
    enc->height     = height;
    enc->buf_cap    = DL165_WIRE_CHUNK_SIZE;
    enc->buf_len    = 0U;
    enc->force_full = true;
    return 0;
}

void dl165_encoder_destroy(dl165_encoder_t *enc)
{
    if (!enc) {
        return;
    }
    free(enc->shadow);
    free(enc->buf);
    memset(enc, 0, sizeof(*enc));
}

void dl165_encoder_invalidate(dl165_encoder_t *enc)
{
    if (enc) {
        enc->force_full = true;
    }
}

static int flush_buf(dl165_encoder_t *enc, dl165_chunk_cb_t emit_cb,
                     void *cb_ctx, size_t *total_sent)
{
    if (enc->buf_len == 0U) {
        return 0;
    }
    if (emit_cb(enc->buf, enc->buf_len, cb_ctx) != 0) {
        return -1;
    }
    *total_sent += enc->buf_len;
    enc->buf_len = 0U;
    return 0;
}

/*
 * Emit a single <=256-pixel WRITERLX16 command covering `pixels[0..count-1]`
 * at byte address `byte_addr` in the 16bpp framebuffer.
 */
static int emit_rlx16_cmd(dl165_encoder_t *enc,
                          uint32_t byte_addr,
                          const uint16_t *pixels,
                          uint32_t count,
                          dl165_chunk_cb_t emit_cb,
                          void *cb_ctx,
                          size_t *total_sent)
{
    if (enc->buf_len + DL165_MAX_CMD_BYTES > enc->buf_cap - 1U) {
        if (flush_buf(enc, emit_cb, cb_ctx, total_sent) != 0) {
            return -1;
        }
    }

    uint8_t *dst = &enc->buf[enc->buf_len];
    size_t pos = 0U;

    dst[pos++] = DL165_MSG_BULK;
    dst[pos++] = DL165_CMD_WRITERLX16;
    dst[pos++] = (uint8_t)((byte_addr >> 16) & 0xFFU);
    dst[pos++] = (uint8_t)((byte_addr >> 8) & 0xFFU);
    dst[pos++] = (uint8_t)(byte_addr & 0xFFU);
    dst[pos++] = (uint8_t)(count == 256U ? 0U : count);

    uint32_t idx = 0U;
    while (idx < count) {
        uint32_t rem = count - idx;

        /* Find how many raw pixels to emit before a worthwhile RLE repeat. */
        uint32_t raw_end = idx;
        uint32_t repeat_len = 0U;

        while (raw_end < count) {
            uint32_t run = 1U;
            uint16_t px = pixels[raw_end];
            while (raw_end + run < count && pixels[raw_end + run] == px) {
                run++;
            }

            if (run >= DL165_MIN_RLE_RUN) {
                /* Include the first pixel of the run as the last raw pixel. */
                raw_end++;
                repeat_len = run - 1U;
                break;
            }
            raw_end++;
        }

        uint32_t raw_count = raw_end - idx;
        if (raw_count > rem) {
            raw_count = rem;
        }

        dst[pos++] = (uint8_t)(raw_count == 256U ? 0U : raw_count);
        for (uint32_t k = 0U; k < raw_count; k++) {
            uint16_t px = pixels[idx + k];
            dst[pos++] = (uint8_t)((px >> 8) & 0xFFU);
            dst[pos++] = (uint8_t)(px & 0xFFU);
        }
        idx += raw_count;

        /* Only emit repeat count when more pixels remain in this command. */
        if (idx < count) {
            if (repeat_len > count - idx) {
                repeat_len = count - idx;
            }
            dst[pos++] = (uint8_t)(repeat_len == 256U ? 0U : repeat_len);
            idx += repeat_len;
        }
    }

    enc->buf_len += pos;
    return 0;
}

static int encode_row_span(dl165_encoder_t *enc,
                           uint32_t y,
                           uint32_t x_start,
                           uint32_t x_end,
                           const uint16_t *line_px,
                           dl165_chunk_cb_t emit_cb,
                           void *cb_ctx,
                           size_t *total_sent)
{
    uint32_t x = x_start;
    while (x < x_end) {
        uint32_t chunk = x_end - x;
        if (chunk > 256U) {
            chunk = 256U;
        }

        uint32_t byte_addr = (y * enc->width + x) * 2U;
        if (emit_rlx16_cmd(enc, byte_addr, &line_px[x], chunk,
                           emit_cb, cb_ctx, total_sent) != 0) {
            return -1;
        }

        memcpy(&enc->shadow[y * enc->width + x],
               &line_px[x],
               (size_t)chunk * sizeof(uint16_t));
        x += chunk;
    }
    return 0;
}

static int encode_rect(dl165_encoder_t *enc,
                       const uint8_t *bgra,
                       size_t bgra_stride,
                       uint32_t rx,
                       uint32_t ry,
                       uint32_t rw,
                       uint32_t rh,
                       bool full_override,
                       uint16_t *line_px,
                       dl165_chunk_cb_t emit_cb,
                       void *cb_ctx,
                       size_t *total_sent)
{
    if (rx >= enc->width || ry >= enc->height || rw == 0U || rh == 0U) {
        return 0;
    }

    uint32_t x_max = rx + rw;
    uint32_t y_max = ry + rh;
    if (x_max > enc->width || x_max < rx) {
        x_max = enc->width;
    }
    if (y_max > enc->height || y_max < ry) {
        y_max = enc->height;
    }

    for (uint32_t y = ry; y < y_max; y++) {
        const uint8_t *src_row = bgra + (size_t)y * bgra_stride;
        uint16_t *shadow_row = &enc->shadow[y * enc->width];

        for (uint32_t x = rx; x < x_max; x++) {
            line_px[x] = bgra_to_rgb565(src_row + (size_t)x * 4U);
        }

        if (full_override) {
            if (encode_row_span(enc, y, rx, x_max, line_px,
                                emit_cb, cb_ctx, total_sent) != 0) {
                return -1;
            }
            continue;
        }

        uint32_t x = rx;
        while (x < x_max) {
            while (x < x_max && line_px[x] == shadow_row[x]) {
                x++;
            }
            if (x >= x_max) {
                break;
            }

            uint32_t span_start = x;
            uint32_t span_end = x + 1U;
            uint32_t gap = 0U;
            x++;

            while (x < x_max) {
                if (line_px[x] != shadow_row[x]) {
                    span_end = x + 1U;
                    gap = 0U;
                } else {
                    gap++;
                    if (gap > DL165_DIFF_GAP) {
                        break;
                    }
                }
                x++;
            }

            if (encode_row_span(enc, y, span_start, span_end, line_px,
                                emit_cb, cb_ctx, total_sent) != 0) {
                return -1;
            }
        }
    }

    return 0;
}

int dl165_encoder_encode_bgra(dl165_encoder_t *enc,
                              const uint8_t *bgra,
                              size_t bgra_stride,
                              const dl165_rect_t *rects,
                              size_t rect_count,
                              dl165_chunk_cb_t emit_cb,
                              void *cb_ctx,
                              size_t *out_bytes_sent)
{
    if (out_bytes_sent) {
        *out_bytes_sent = 0U;
    }
    if (!enc || !enc->shadow || !enc->buf || !bgra || !emit_cb) {
        return -1;
    }
    if (bgra_stride < (size_t)enc->width * 4U) {
        return -1;
    }

    uint16_t line_px[2048];
    size_t total_sent = 0U;
    bool full_frame = enc->force_full || !rects || rect_count == 0U;

    enc->buf_len = 0U;

    if (full_frame) {
        if (encode_rect(enc, bgra, bgra_stride,
                        0U, 0U, enc->width, enc->height,
                        enc->force_full, line_px,
                        emit_cb, cb_ctx, &total_sent) != 0) {
            return -1;
        }
    } else {
        for (size_t i = 0U; i < rect_count; i++) {
            if (encode_rect(enc, bgra, bgra_stride,
                            rects[i].x, rects[i].y, rects[i].w, rects[i].h,
                            false, line_px,
                            emit_cb, cb_ctx, &total_sent) != 0) {
                return -1;
            }
        }
    }

    if (enc->buf_len > 0U) {
        enc->buf[enc->buf_len++] = DL165_MSG_BULK;
        if (flush_buf(enc, emit_cb, cb_ctx, &total_sent) != 0) {
            return -1;
        }
    }

    enc->force_full = false;
    if (out_bytes_sent) {
        *out_bytes_sent = total_sent;
    }
    return 0;
}
