/*
 * gud_proto.c — Generic USB Display (GUD) wire protocol implementation.
 *
 * Wire structures strictly match mainline Linux `include/drm/gud.h` (`__packed`,
 * little-endian):
 *
 *   gud_display_descriptor_req (30 bytes):
 *     [0..3]   le32 magic            (0x1d50614d)
 *     [4]      u8   version          (1)
 *     [5..8]   le32 flags            (GUD_DISPLAY_FLAG_STATUS_ON_SET)
 *     [9]      u8   compression      (GUD_COMPRESSION_LZ4)
 *     [10..13] le32 max_buffer_size  (5 MiB)
 *     [14..17] le32 min_width        (320)
 *     [18..21] le32 max_width        (2048)
 *     [22..25] le32 min_height       (200)
 *     [26..29] le32 max_height       (2048)
 *
 *   gud_connector_descriptor_req (5 bytes):
 *     [0]      u8   connector_type   (GUD_CONNECTOR_TYPE_PANEL = 0)
 *     [1..4]   le32 flags            (0)
 *
 *   gud_display_mode_req (24 bytes):
 *     [0..3]   le32 clock            (pixel clock in kHz)
 *     [4..5]   le16 hdisplay
 *     [6..7]   le16 hsync_start
 *     [8..9]   le16 hsync_end
 *     [10..11] le16 htotal
 *     [12..13] le16 vdisplay
 *     [14..15] le16 vsync_start
 *     [16..17] le16 vsync_end
 *     [18..19] le16 vtotal
 *     [20..23] le32 flags
 *
 *   gud_set_buffer_req (25 bytes):
 *     [0..3]   le32 x
 *     [4..7]   le32 y
 *     [8..11]  le32 width
 *     [12..15] le32 height
 *     [16..19] le32 length
 *     [20]     u8   compression
 *     [21..24] le32 compressed_length
 *
 *   gud_state_req (26 + N * 10 bytes):
 *     [0..23]  gud_display_mode_req mode
 *     [24]     u8   format
 *     [25]     u8   connector
 *     [26..]   gud_property_req properties[N]  (10 bytes each: le16 prop, le64 val)
 */

#include "gud_proto.h"
#include "lz4_block.h"

#include <string.h>

static void write_le16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xFFU);
    p[1] = (uint8_t)((v >> 8) & 0xFFU);
}

static void write_le32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFFU);
    p[1] = (uint8_t)((v >> 8) & 0xFFU);
    p[2] = (uint8_t)((v >> 16) & 0xFFU);
    p[3] = (uint8_t)((v >> 24) & 0xFFU);
}

static uint16_t read_le16(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t read_le32(const uint8_t *p)
{
    return ((uint32_t)p[0]) |
           ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

/* Accept only USB vendor-type, interface-recipient requests targeting interface 0. */
static bool is_valid_gud_req(uint8_t bmRequestType, uint16_t wIndex)
{
    const bool is_vendor    = (bmRequestType & 0x60U) == 0x40U;
    const bool is_interface = (bmRequestType & 0x1FU) == 0x01U;
    return is_vendor && is_interface && (wIndex == 0U);
}

static int copy_reply(const uint8_t *src, size_t src_len,
                      uint16_t wLength, uint8_t *out_buf, size_t out_cap)
{
    size_t n = src_len;
    if (n > (size_t)wLength) {
        n = (size_t)wLength;
    }
    if (n > out_cap) {
        n = out_cap;
    }
    if (n > 0U && out_buf && src) {
        memcpy(out_buf, src, n);
    }
    return (int)n;
}

/*
 * Pack a 24-byte `gud_display_mode_req` using the same CVT-RB style reduced
 * blanking margins as `core/edid.c` (keeps pixel clock low for USB 2.0).
 */
static void pack_mode(uint8_t out[GUD_DISPLAY_MODE_SIZE],
                      uint16_t width, uint16_t height, uint8_t hz,
                      bool preferred)
{
    const uint16_t h_fp    = 48U;
    const uint16_t h_sw    = 32U;
    const uint16_t h_blank = 160U;

    const uint16_t v_fp    = 3U;
    const uint16_t v_sw    = 6U;
    const uint16_t v_blank = 35U;

    const uint16_t h_sync_start = (uint16_t)(width + h_fp);
    const uint16_t h_sync_end   = (uint16_t)(h_sync_start + h_sw);
    const uint16_t h_total      = (uint16_t)(width + h_blank);

    const uint16_t v_sync_start = (uint16_t)(height + v_fp);
    const uint16_t v_sync_end   = (uint16_t)(v_sync_start + v_sw);
    const uint16_t v_total      = (uint16_t)(height + v_blank);

    const uint32_t clock_khz = ((uint32_t)h_total * (uint32_t)v_total * (uint32_t)hz) / 1000U;
    uint32_t flags = GUD_DISPLAY_MODE_FLAG_PHSYNC | GUD_DISPLAY_MODE_FLAG_NVSYNC;
    if (preferred) {
        flags |= GUD_DISPLAY_MODE_FLAG_PREFERRED;
    }

    write_le32(&out[0],  clock_khz);
    write_le16(&out[4],  width);
    write_le16(&out[6],  h_sync_start);
    write_le16(&out[8],  h_sync_end);
    write_le16(&out[10], h_total);
    write_le16(&out[12], height);
    write_le16(&out[14], v_sync_start);
    write_le16(&out[16], v_sync_end);
    write_le16(&out[18], v_total);
    write_le32(&out[20], flags);
}

static void mark_full_fb_dirty(dl165_fb_t *fb)
{
    if (!fb) {
        return;
    }
    fb->has_dirty = true;
    fb->dirty_x1 = 0U;
    fb->dirty_y1 = 0U;
    fb->dirty_x2 = fb->width;
    fb->dirty_y2 = fb->height;
}

void gud_proto_init(gud_proto_t *proto, dl165_fb_t *fb,
                    uint16_t pref_width, uint16_t pref_height, uint8_t pref_hz)
{
    memset(proto, 0, sizeof(*proto));
    proto->fb = fb;

    if (pref_width < GUD_MIN_WIDTH || pref_width > GUD_MAX_WIDTH ||
        pref_height < GUD_MIN_HEIGHT || pref_height > GUD_MAX_HEIGHT ||
        pref_hz < 24U || pref_hz > 75U) {
        pref_width = 1280U;
        pref_height = 800U;
        pref_hz = 60U;
    }

    proto->pref_width = pref_width;
    proto->pref_height = pref_height;
    proto->pref_hz = pref_hz;
    proto->last_status = GUD_STATUS_OK;
    proto->controller_enabled = true;
    proto->display_enabled = true;

    (void)dl165_edid_generate(proto->edid, pref_width, pref_height, pref_hz);
}

int gud_proto_handle_ep0_in(gud_proto_t *proto,
                            uint8_t bmRequestType,
                            uint8_t bRequest,
                            uint16_t wValue,
                            uint16_t wIndex,
                            uint16_t wLength,
                            uint8_t *out_buf,
                            size_t out_cap)
{
    if (!proto || !is_valid_gud_req(bmRequestType, wIndex)) {
        return -1;
    }
    proto->total_ep0_reqs++;

    switch (bRequest) {
    case GUD_REQ_GET_STATUS: {
        /* Do not overwrite `last_status` while reporting it. */
        uint8_t st = proto->last_status;
        return copy_reply(&st, 1U, wLength, out_buf, out_cap);
    }

    case GUD_REQ_GET_DESCRIPTOR: {
        uint8_t desc[GUD_DESCRIPTOR_SIZE];
        memset(desc, 0, sizeof(desc));
        write_le32(&desc[0],  GUD_DISPLAY_MAGIC);
        desc[4] = GUD_PROTOCOL_VERSION;
        write_le32(&desc[5],  GUD_DISPLAY_FLAG_STATUS_ON_SET);
        desc[9] = GUD_COMPRESSION_LZ4;
        write_le32(&desc[10], GUD_MAX_BUFFER_SIZE);
        write_le32(&desc[14], GUD_MIN_WIDTH);
        write_le32(&desc[18], GUD_MAX_WIDTH);
        write_le32(&desc[22], GUD_MIN_HEIGHT);
        write_le32(&desc[26], GUD_MAX_HEIGHT);
        proto->last_status = GUD_STATUS_OK;
        return copy_reply(desc, sizeof(desc), wLength, out_buf, out_cap);
    }

    case GUD_REQ_GET_FORMATS: {
        uint8_t fmt = GUD_PIXEL_FORMAT_RGB565;
        proto->last_status = GUD_STATUS_OK;
        return copy_reply(&fmt, 1U, wLength, out_buf, out_cap);
    }

    case GUD_REQ_GET_PROPERTIES: {
        /*
         * Return one 10-byte dummy entry (prop=0, val=0) instead of a 0-byte
         * ZLP: MediaTek MT8173 `musb-mtu3d` drops 0-byte EP0 IN writes, which
         * causes Linux `gud.ko` to time out with -110. Mainline `gud.ko`
         * silently skips unknown property ID 0 and registers zero properties.
         */
        uint8_t dummy[GUD_PROPERTY_SIZE];
        memset(dummy, 0, sizeof(dummy));
        proto->last_status = GUD_STATUS_OK;
        return copy_reply(dummy, sizeof(dummy), wLength, out_buf, out_cap);
    }

    case GUD_REQ_GET_CONNECTORS: {
        uint8_t conn[GUD_CONNECTOR_DESC_SIZE];
        conn[0] = GUD_CONNECTOR_TYPE_PANEL;
        write_le32(&conn[1], 0U);
        proto->last_status = GUD_STATUS_OK;
        return copy_reply(conn, sizeof(conn), wLength, out_buf, out_cap);
    }

    case GUD_REQ_GET_CONNECTOR_PROPERTIES: {
        if (wValue != 0U) {
            proto->last_status = GUD_STATUS_INVALID_PARAMETER;
            return -1;
        }
        /* Same MT8173 ZLP workaround as GUD_REQ_GET_PROPERTIES above. */
        uint8_t dummy[GUD_PROPERTY_SIZE];
        memset(dummy, 0, sizeof(dummy));
        proto->last_status = GUD_STATUS_OK;
        return copy_reply(dummy, sizeof(dummy), wLength, out_buf, out_cap);
    }

    case GUD_REQ_GET_CONNECTOR_STATUS: {
        if (wValue != 0U) {
            proto->last_status = GUD_STATUS_INVALID_PARAMETER;
            return -1;
        }
        uint8_t status = GUD_CONNECTOR_STATUS_CONNECTED;
        proto->last_status = GUD_STATUS_OK;
        return copy_reply(&status, 1U, wLength, out_buf, out_cap);
    }

    case GUD_REQ_GET_CONNECTOR_MODES: {
        if (wValue != 0U) {
            proto->last_status = GUD_STATUS_INVALID_PARAMETER;
            return -1;
        }
        uint8_t modes[2U * GUD_DISPLAY_MODE_SIZE];
        pack_mode(&modes[0], proto->pref_width, proto->pref_height, proto->pref_hz, true);

        const bool portrait = (proto->pref_height > proto->pref_width);
        if (portrait) {
            if (proto->pref_height >= 1920U) {
                pack_mode(&modes[GUD_DISPLAY_MODE_SIZE], 800U, 1280U, 60U, false);
            } else {
                pack_mode(&modes[GUD_DISPLAY_MODE_SIZE], 1200U, 1920U, 30U, false);
            }
        } else {
            if (proto->pref_width >= 1920U) {
                pack_mode(&modes[GUD_DISPLAY_MODE_SIZE], 1280U, 800U, 60U, false);
            } else {
                pack_mode(&modes[GUD_DISPLAY_MODE_SIZE], 1920U, 1200U, 60U, false);
            }
        }
        proto->last_status = GUD_STATUS_OK;
        return copy_reply(modes, sizeof(modes), wLength, out_buf, out_cap);
    }

    case GUD_REQ_GET_CONNECTOR_EDID:
        if (wValue != 0U) {
            proto->last_status = GUD_STATUS_INVALID_PARAMETER;
            return -1;
        }
        proto->last_status = GUD_STATUS_OK;
        return copy_reply(proto->edid, sizeof(proto->edid), wLength, out_buf, out_cap);

    default:
        proto->last_status = GUD_STATUS_REQUEST_NOT_SUPPORTED;
        return -1;
    }
}

int gud_proto_handle_ep0_out(gud_proto_t *proto,
                             uint8_t bmRequestType,
                             uint8_t bRequest,
                             uint16_t wValue,
                             uint16_t wIndex,
                             const uint8_t *data,
                             size_t len)
{
    if (!proto || !is_valid_gud_req(bmRequestType, wIndex)) {
        return GUD_EVT_ERROR;
    }
    proto->total_ep0_reqs++;

    switch (bRequest) {
    case GUD_REQ_SET_CONNECTOR_FORCE_DETECT:
        if (wValue != 0U || len != 0U) {
            proto->last_status = GUD_STATUS_PROTOCOL_ERROR;
            return GUD_EVT_ERROR;
        }
        proto->last_status = GUD_STATUS_OK;
        return GUD_EVT_NONE;

    case GUD_REQ_SET_BUFFER: {
        if (!data || len != GUD_SET_BUFFER_SIZE) {
            proto->last_status = GUD_STATUS_PROTOCOL_ERROR;
            return GUD_EVT_ERROR;
        }
        if (!proto->fb) {
            proto->last_status = GUD_STATUS_ERROR;
            return GUD_EVT_ERROR;
        }

        uint32_t x       = read_le32(&data[0]);
        uint32_t y       = read_le32(&data[4]);
        uint32_t width   = read_le32(&data[8]);
        uint32_t height  = read_le32(&data[12]);
        uint32_t length  = read_le32(&data[16]);
        uint8_t  comp    = data[20];
        uint32_t comp_len = read_le32(&data[21]);

        if (width == 0U || height == 0U ||
            x > proto->fb->width || y > proto->fb->height ||
            width > proto->fb->width - x || height > proto->fb->height - y) {
            proto->last_status = GUD_STATUS_INVALID_PARAMETER;
            return GUD_EVT_ERROR;
        }

        uint64_t expected_len = (uint64_t)width * (uint64_t)height * 2ULL;
        if (length != expected_len || length > GUD_MAX_BUFFER_SIZE) {
            proto->last_status = GUD_STATUS_INVALID_PARAMETER;
            return GUD_EVT_ERROR;
        }

        uint32_t wire_len;
        if (comp == 0U) {
            wire_len = length;
        } else if (comp == GUD_COMPRESSION_LZ4) {
            if (comp_len == 0U || comp_len > GUD_MAX_BUFFER_SIZE) {
                proto->last_status = GUD_STATUS_INVALID_PARAMETER;
                return GUD_EVT_ERROR;
            }
            wire_len = comp_len;
        } else {
            proto->last_status = GUD_STATUS_INVALID_PARAMETER;
            return GUD_EVT_ERROR;
        }

        proto->pending_buf.x = x;
        proto->pending_buf.y = y;
        proto->pending_buf.width = width;
        proto->pending_buf.height = height;
        proto->pending_buf.length = length;
        proto->pending_buf.compressed_length = comp_len;
        proto->pending_buf.wire_length = wire_len;
        proto->pending_buf.compression = comp;
        proto->has_pending_buf = true;
        proto->last_status = GUD_STATUS_OK;
        return GUD_EVT_BUFFER_ARMED;
    }

    case GUD_REQ_SET_STATE_CHECK: {
        if (!data || len < GUD_STATE_BASE_SIZE ||
            ((len - GUD_STATE_BASE_SIZE) % GUD_PROPERTY_SIZE) != 0U) {
            proto->last_status = GUD_STATUS_PROTOCOL_ERROR;
            return GUD_EVT_ERROR;
        }

        uint16_t hdisplay  = read_le16(&data[4]);
        uint16_t vdisplay  = read_le16(&data[12]);
        uint8_t  format    = data[24];
        uint8_t  connector = data[25];

        if (format != GUD_PIXEL_FORMAT_RGB565 || connector != 0U ||
            hdisplay < GUD_MIN_WIDTH || hdisplay > GUD_MAX_WIDTH ||
            vdisplay < GUD_MIN_HEIGHT || vdisplay > GUD_MAX_HEIGHT) {
            proto->last_status = GUD_STATUS_INVALID_PARAMETER;
            return GUD_EVT_ERROR;
        }
        if (proto->fb && (size_t)hdisplay * (size_t)vdisplay > proto->fb->pixel_cap) {
            proto->last_status = GUD_STATUS_INVALID_PARAMETER;
            return GUD_EVT_ERROR;
        }

        proto->pending_width = hdisplay;
        proto->pending_height = vdisplay;
        proto->has_pending_state = true;
        proto->last_status = GUD_STATUS_OK;
        return GUD_EVT_NONE;
    }

    case GUD_REQ_SET_STATE_COMMIT:
        if (len != 0U) {
            proto->last_status = GUD_STATUS_PROTOCOL_ERROR;
            return GUD_EVT_ERROR;
        }
        proto->last_status = GUD_STATUS_OK;
        if (proto->has_pending_state) {
            if (proto->fb) {
                dl165_fb_resize(proto->fb, proto->pending_width, proto->pending_height);
            }
            proto->has_pending_state = false;
            return GUD_EVT_MODE_CHANGED;
        }
        return GUD_EVT_NONE;

    case GUD_REQ_SET_CONTROLLER_ENABLE:
    case GUD_REQ_SET_DISPLAY_ENABLE: {
        if (!data || len != 1U) {
            proto->last_status = GUD_STATUS_PROTOCOL_ERROR;
            return GUD_EVT_ERROR;
        }
        bool enabled = (data[0] != 0U);
        if (bRequest == GUD_REQ_SET_CONTROLLER_ENABLE) {
            proto->controller_enabled = enabled;
        } else {
            proto->display_enabled = enabled;
        }

        if (proto->fb) {
            bool blanked = !(proto->controller_enabled && proto->display_enabled);
            if (blanked) {
                if (proto->fb->pixels && proto->fb->width > 0U && proto->fb->height > 0U) {
                    size_t bytes = (size_t)proto->fb->width * (size_t)proto->fb->height * sizeof(uint16_t);
                    memset(proto->fb->pixels, 0, bytes);
                }
                proto->fb->blanked = true;
                mark_full_fb_dirty(proto->fb);
            } else {
                proto->fb->blanked = false;
            }
        }
        proto->last_status = GUD_STATUS_OK;
        return GUD_EVT_BLANK_CHANGED;
    }

    default:
        proto->last_status = GUD_STATUS_REQUEST_NOT_SUPPORTED;
        return GUD_EVT_ERROR;
    }
}

int gud_proto_apply_rect(dl165_fb_t *fb,
                         uint32_t x, uint32_t y,
                         uint32_t width, uint32_t height,
                         bool is_lz4,
                         const uint8_t *payload, size_t payload_len,
                         uint8_t *scratch, size_t scratch_cap)
{
    if (!fb || !fb->pixels || width == 0U || height == 0U) {
        return -1;
    }
    if (x > fb->width || y > fb->height ||
        width > fb->width - x || height > fb->height - y) {
        return -1;
    }
    if ((size_t)fb->width * (size_t)fb->height > fb->pixel_cap) {
        return -1;
    }

    size_t row_bytes = (size_t)width * 2U;
    size_t expected_bytes = row_bytes * (size_t)height;

#if __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
    /*
     * Zero-copy fast path for full-width rectangles on little-endian hosts:
     * decode LZ4 (or memcpy raw RGB565) straight into `fb->pixels`, skipping
     * the intermediate scratch buffer copy entirely.
     */
    if (x == 0U && width == fb->width) {
        if (!payload) {
            return -1;
        }
        uint8_t *dst_direct = (uint8_t *)&fb->pixels[(size_t)y * (size_t)fb->width];
        if (is_lz4) {
            int dec = lz4_block_decompress(payload, payload_len, dst_direct, expected_bytes);
            if (dec < 0 || (size_t)dec != expected_bytes) {
                return -1;
            }
        } else {
            if (payload_len != expected_bytes) {
                return -1;
            }
            memcpy(dst_direct, payload, expected_bytes);
        }
        goto mark_dirty;
    }
#endif

    const uint8_t *src_bytes = NULL;

    if (is_lz4) {
        if (!scratch || scratch_cap < expected_bytes || !payload) {
            return -1;
        }
        int dec = lz4_block_decompress(payload, payload_len, scratch, expected_bytes);
        if (dec < 0 || (size_t)dec != expected_bytes) {
            return -1;
        }
        src_bytes = scratch;
    } else {
        if (!payload || payload_len != expected_bytes) {
            return -1;
        }
        src_bytes = payload;
    }

    /* GUD RGB565 is native little-endian on the wire (unlike DL-165 BE16). */
    for (uint32_t row = 0U; row < height; row++) {
        uint16_t *dst_row = &fb->pixels[(size_t)(y + row) * (size_t)fb->width + (size_t)x];
        const uint8_t *src_row = src_bytes + (size_t)row * row_bytes;
#if __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
        memcpy(dst_row, src_row, row_bytes);
#else
        for (uint32_t col = 0U; col < width; col++) {
            dst_row[col] = read_le16(&src_row[(size_t)col * 2U]);
        }
#endif
    }

#if __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
mark_dirty:
#endif
    {
        uint32_t x2 = x + width;
        uint32_t y2 = y + height;
        if (!fb->has_dirty) {
            fb->has_dirty = true;
            fb->dirty_x1 = x;
            fb->dirty_y1 = y;
            fb->dirty_x2 = x2;
            fb->dirty_y2 = y2;
        } else {
            if (x < fb->dirty_x1) fb->dirty_x1 = x;
            if (y < fb->dirty_y1) fb->dirty_y1 = y;
            if (x2 > fb->dirty_x2) fb->dirty_x2 = x2;
            if (y2 > fb->dirty_y2) fb->dirty_y2 = y2;
        }
    }

    return 0;
}
