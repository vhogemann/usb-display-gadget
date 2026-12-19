/*
 * dl165_proto.c — Clean, readable DisplayLink DL-165 (`udl`) protocol decoder.
 *
 * Byte-order note:
 *   Linux `udl_transfer.c` sends 16-bit RGB565 pixels in BIG-ENDIAN order
 *   (high byte first, low byte second):
 *       bit 15..11 = Red (5 bits)
 *       bit 10..5  = Green (6 bits)
 *       bit  4..0  = Blue (5 bits)
 *   We reconstruct each uint16_t in host (little-endian) byte order as
 *       ((uint16_t)hi << 8) | lo
 *   so SDL2 (`SDL_PIXELFORMAT_RGB565`) and OpenGL ES (`GL_UNSIGNED_SHORT_5_6_5`)
 *   can display the framebuffer directly with zero extra conversion!
 */

#include "dl165_proto.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/*
 * In DisplayLink commands, a 1-byte pixel count of 0 means 256 pixels
 * (because a 0-pixel write would be useless, this gives range 1..256).
 */
static inline uint32_t decode_count_byte(uint8_t b)
{
    return (b == 0U) ? 256U : (uint32_t)b;
}

/*
 * Translate a 24-bit device address inside the active front window into a
 * packed RGB565 byte offset inside `fb`. Returns `fb->pixel_cap * 2` if
 * outside the active front window or inside stride padding.
 */
static inline uint32_t fb_offset(const dl165_proto_t *proto, uint32_t dev_addr)
{
    if (!proto->fb || dev_addr < proto->base16_addr) {
        return proto->fb ? (uint32_t)(proto->fb->pixel_cap * 2U) : 0U;
    }
    uint32_t rel = dev_addr - proto->base16_addr;
    if (proto->stride16_bytes > 0U &&
        proto->stride16_bytes != proto->fb->width * 2U) {
        uint32_t y = rel / proto->stride16_bytes;
        uint32_t x_byte = rel % proto->stride16_bytes;
        if (x_byte >= proto->fb->width * 2U) {
            return (uint32_t)(proto->fb->pixel_cap * 2U); /* Ignore stride pad */
        }
        return y * (proto->fb->width * 2U) + x_byte;
    }
    return rel;
}

/*
 * Copy the active display window starting at `proto->base16_addr` from the
 * 16 MiB virtual VRAM shadow into `proto->fb->pixels`, marking the entire
 * frame dirty so the renderer presents the page-flipped image atomically.
 */
static void flush_vram_to_fb(dl165_proto_t *proto)
{
    if (!proto->vram || !proto->fb || !proto->fb->pixels ||
        proto->fb->width == 0U || proto->fb->height == 0U) {
        return;
    }

    uint32_t w = proto->fb->width;
    uint32_t h = proto->fb->height;
    uint32_t row_bytes = w * (uint32_t)sizeof(uint16_t);
    uint32_t stride = (proto->stride16_bytes >= row_bytes) ? proto->stride16_bytes : row_bytes;
    uint64_t total_src = (uint64_t)proto->base16_addr + (uint64_t)stride * (uint64_t)h;
    if ((size_t)w * (size_t)h > proto->fb->pixel_cap) {
        return;
    }
    if (proto->base16_addr >= DL165_VRAM_SIZE) {
        return;
    }

    if (stride == row_bytes && total_src <= (uint64_t)DL165_VRAM_SIZE) {
        memcpy(proto->fb->pixels, &proto->vram[proto->base16_addr],
               (size_t)row_bytes * (size_t)h);
    } else {
        uint8_t *dst_bytes = (uint8_t *)proto->fb->pixels;
        for (uint32_t y = 0U; y < h; y++) {
            uint64_t src_off = (uint64_t)proto->base16_addr + (uint64_t)y * (uint64_t)stride;
            if (src_off + row_bytes > (uint64_t)DL165_VRAM_SIZE) {
                break;
            }
            memcpy(&dst_bytes[(size_t)y * (size_t)row_bytes],
                   &proto->vram[src_off], row_bytes);
        }
    }

    proto->fb->has_dirty = true;
    proto->fb->dirty_x1 = 0U;
    proto->fb->dirty_y1 = 0U;
    proto->fb->dirty_x2 = w;
    proto->fb->dirty_y2 = h;
    proto->last_flipped_base16 = proto->base16_addr;
}

static inline bool addr_in_front_window(const dl165_proto_t *proto, uint32_t dev_addr)
{
    if (!proto->fb || dev_addr < proto->base16_addr) {
        return false;
    }
    uint32_t stride = (proto->stride16_bytes > 0U)
        ? proto->stride16_bytes
        : (proto->fb->width * 2U);
    uint64_t win_bytes = (uint64_t)stride * (uint64_t)proto->fb->height;
    return (uint64_t)(dev_addr - proto->base16_addr) < win_bytes;
}

static inline void vram_put_pixel(dl165_proto_t *proto, uint32_t dev_addr, uint16_t rgb565)
{
    if (proto->vram && dev_addr <= DL165_VRAM_SIZE - 2U) {
        proto->vram[dev_addr]      = (uint8_t)(rgb565 & 0xFFU);
        proto->vram[dev_addr + 1U] = (uint8_t)((rgb565 >> 8) & 0xFFU);
    }
    if (addr_in_front_window(proto, dev_addr)) {
        dl165_fb_put_pixel_at_byte_addr(proto->fb, fb_offset(proto, dev_addr), rgb565);
    }
}

static inline void vram_fill_pixels(dl165_proto_t *proto, uint32_t dev_addr,
                                    uint16_t rgb565, uint32_t count)
{
    uint8_t lo = (uint8_t)(rgb565 & 0xFFU);
    uint8_t hi = (uint8_t)((rgb565 >> 8) & 0xFFU);
    for (uint32_t i = 0U; i < count; i++) {
        uint32_t a = dev_addr + i * 2U;
        if (proto->vram && a <= DL165_VRAM_SIZE - 2U) {
            proto->vram[a]      = lo;
            proto->vram[a + 1U] = hi;
        }
        if (addr_in_front_window(proto, a)) {
            dl165_fb_put_pixel_at_byte_addr(proto->fb, fb_offset(proto, a), rgb565);
        }
    }
}

static inline void vram_copy_pixels(dl165_proto_t *proto, uint32_t dst_addr,
                                    uint32_t src_addr, uint32_t count)
{
    uint64_t bytes = (uint64_t)count * 2ULL;
    if (proto->vram && bytes > 0ULL &&
        (uint64_t)dst_addr + bytes <= (uint64_t)DL165_VRAM_SIZE &&
        (uint64_t)src_addr + bytes <= (uint64_t)DL165_VRAM_SIZE) {
        memmove(&proto->vram[dst_addr], &proto->vram[src_addr], (size_t)bytes);
        /* Mirror into active front buffer when destination overlaps the visible screen. */
        if (proto->fb) {
            for (uint32_t i = 0U; i < count; i++) {
                uint32_t a = dst_addr + i * 2U;
                if (addr_in_front_window(proto, a)) {
                    uint16_t px = (uint16_t)((uint16_t)proto->vram[a] |
                                             ((uint16_t)proto->vram[a + 1U] << 8));
                    dl165_fb_put_pixel_at_byte_addr(proto->fb, fb_offset(proto, a), px);
                }
            }
        }
    } else if (proto->fb) {
        dl165_fb_copy_pixels(proto->fb,
                             fb_offset(proto, dst_addr),
                             fb_offset(proto, src_addr),
                             count);
    }
}

static inline void put_le32_bytes(uint8_t out[4], uint32_t v)
{
    out[0] = (uint8_t)((v >>  0) & 0xFFU);
    out[1] = (uint8_t)((v >>  8) & 0xFFU);
    out[2] = (uint8_t)((v >> 16) & 0xFFU);
    out[3] = (uint8_t)((v >> 24) & 0xFFU);
}

/*
 * Build the 26-byte DisplayLink vendor firmware descriptor (type 0x5F).
 *
 * Includes the 3 TLV keys recognized by Windows DisplayLink 11.x and Linux `udl`:
 *   - 0x0200 MaxArea   (proto->sku_pixel_limit = 2,500,000 px)
 *   - 0x0201 MaxWidth  (DL165_MAX_WIDTH = 2048 px)
 *   - 0x0202 MaxHeight (DL165_MAX_HEIGHT = 2048 px, allows portrait modes)
 */
static void build_vendor_desc(const dl165_proto_t *proto,
                              uint8_t desc[DL165_VENDOR_DESC_SIZE])
{
    desc[0] = DL165_VENDOR_DESC_SIZE;
    desc[1] = DL165_DESC_TYPE_VENDOR;
    desc[2] = 0x01U; /* version = 0x0001 (LE16) */
    desc[3] = 0x00U;
    desc[4] = (uint8_t)(DL165_VENDOR_DESC_SIZE - 2U);

    /* TLV 1: MaxArea (0x0200) */
    desc[5] = 0x00U;
    desc[6] = 0x02U;
    desc[7] = 0x04U;
    put_le32_bytes(&desc[8], proto->sku_pixel_limit);

    /* TLV 2: MaxWidth (0x0201) */
    desc[12] = 0x01U;
    desc[13] = 0x02U;
    desc[14] = 0x04U;
    put_le32_bytes(&desc[15], DL165_MAX_WIDTH);

    /* TLV 3: MaxHeight (0x0202) */
    desc[19] = 0x02U;
    desc[20] = 0x02U;
    desc[21] = 0x04U;
    put_le32_bytes(&desc[22], DL165_MAX_HEIGHT);
}

/*
 * DisplayLink CRC checksum over `desc[2..end]` (polynomial 0x101E), returned
 * by vendor EP0 request `0xC0 0x05` to verify the `0x5F` firmware descriptor.
 */
static uint32_t compute_vendor_desc_checksum(const uint8_t *bytes, size_t len)
{
    uint32_t checksum = 0U;
    for (size_t i = 0U; i < len; i++) {
        uint32_t value = (uint32_t)bytes[i];
        checksum = (((value ^ checksum) & 1U) ? 0x101EU : 0U) ^ checksum;
        checksum = ((((value >> 1) ^ (checksum >> 1)) & 1U) ? 0x101EU : 0U) ^ (checksum >> 1);
        checksum = ((((value >> 2) ^ (checksum >> 1)) & 1U) ? 0x101EU : 0U) ^ (checksum >> 1);
        checksum = ((((value >> 3) ^ (checksum >> 1)) & 1U) ? 0x101EU : 0U) ^ (checksum >> 1);
        checksum = ((((value >> 4) ^ (checksum >> 1)) & 1U) ? 0x101EU : 0U) ^ (checksum >> 1);
        checksum = ((((value >> 5) ^ (checksum >> 1)) & 1U) ? 0x101EU : 0U) ^ (checksum >> 1);
        checksum = ((((value >> 6) ^ (checksum >> 1)) & 1U) ? 0x101EU : 0U) ^ (checksum >> 1);
        checksum = (((((value >> 7) ^ (checksum >> 1)) & 1U) ? 0x101EU : 0U) ^ (checksum >> 1)) >> 1;
    }
    return checksum;
}

/*
 * Handle a single DisplayLink register write (`0xAF 0x20 <reg> <val>`).
 *
 * Linux `udl_modeset.c` writes timing & resolution registers while register
 * 0xFF is unlocked (0xFF), then writes 0x00 to register 0xFF to commit.
 * Windows DisplayLink may commit using a non-zero write to 0xFF as well, so
 * we apply valid HxV modes whenever register 0xFF is written.
 */
static void apply_register_write(dl165_proto_t *proto, uint8_t reg, uint8_t val)
{
    proto->regs[reg] = val;
    /* Keep the 0xC300..0xC3FF register mirror in sync inside ram_window. */
    proto->ram_window[0x0300U + (size_t)reg] = val;

    switch (reg) {
    case DL165_REG_BASE16_ADDR2:
    case DL165_REG_BASE16_ADDR1:
    case DL165_REG_BASE16_ADDR0:
        proto->base16_addr = ((uint32_t)proto->regs[DL165_REG_BASE16_ADDR2] << 16) |
                             ((uint32_t)proto->regs[DL165_REG_BASE16_ADDR1] << 8)  |
                             ((uint32_t)proto->regs[DL165_REG_BASE16_ADDR0]);
        /*
         * Windows DisplayLink flips between two buffers (e.g. 0x306000 <-> 0xB06000)
         * by writing registers 0x20, 0x21, then 0x22. Flush atomically on 0x22!
         */
        if (reg == DL165_REG_BASE16_ADDR0 && proto->fb && !proto->fb->blanked &&
            proto->base16_addr != proto->last_flipped_base16) {
            flush_vram_to_fb(proto);
        }
        break;

    case DL165_REG_STRIDE16_ADDR2:
    case DL165_REG_STRIDE16_ADDR1:
    case DL165_REG_STRIDE16_ADDR0:
        proto->stride16_bytes = ((uint32_t)proto->regs[DL165_REG_STRIDE16_ADDR2] << 16) |
                                ((uint32_t)proto->regs[DL165_REG_STRIDE16_ADDR1] << 8)  |
                                ((uint32_t)proto->regs[DL165_REG_STRIDE16_ADDR0]);
        break;

    case DL165_REG_BLANKMODE: {
        /* 0x00 = display ON/visible; non-zero = blanked or powered down. */
        bool want_blank = (val != 0x00U);
        if (want_blank && proto->fb->pixels &&
            proto->fb->width > 0U && proto->fb->height > 0U) {
            /* Clear displayed pixels (leaving VRAM intact) so stale frames never flash. */
            memset(proto->fb->pixels, 0,
                   (size_t)proto->fb->width * (size_t)proto->fb->height * sizeof(uint16_t));
        }
        if (proto->fb->blanked != want_blank || want_blank) {
            proto->fb->blanked = want_blank;
            if (!want_blank) {
                flush_vram_to_fb(proto);
            } else {
                proto->fb->has_dirty = true;
                proto->fb->dirty_x1 = 0U;
                proto->fb->dirty_y1 = 0U;
                proto->fb->dirty_x2 = proto->fb->width;
                proto->fb->dirty_y2 = proto->fb->height;
            }
        }
        break;
    }

    case DL165_REG_VIDREG_LOCK: {
        uint32_t w = ((uint32_t)proto->regs[DL165_REG_HPIXELS_HI] << 8) |
                     ((uint32_t)proto->regs[DL165_REG_HPIXELS_LO]);
        uint32_t h = ((uint32_t)proto->regs[DL165_REG_VPIXELS_HI] << 8) |
                     ((uint32_t)proto->regs[DL165_REG_VPIXELS_LO]);

        if (w >= 320U && w <= DL165_MAX_WIDTH &&
            h >= 240U && h <= DL165_MAX_HEIGHT) {
            if (w != proto->fb->width || h != proto->fb->height) {
                fprintf(stderr, "[dl165] Modeset committed: %ux%u (base16=0x%06x stride16=%u lock=0x%02x)\n",
                        w, h, proto->base16_addr, proto->stride16_bytes, val);
                dl165_fb_resize(proto->fb, w, h);
            }
        }
        if (proto->fb && !proto->fb->blanked &&
            proto->base16_addr != proto->last_flipped_base16) {
            flush_vram_to_fb(proto);
        }
        break;
    }

    default:
        /* Other timing/LFSR registers are stored in proto->regs[] and ignored. */
        break;
    }
}

void dl165_proto_init(dl165_proto_t *proto, dl165_fb_t *fb,
                      uint16_t pref_width, uint16_t pref_height, uint8_t pref_hz)
{
    memset(proto, 0, sizeof(*proto));
    proto->fb = fb;
    proto->sku_pixel_limit = 2500000U; /* Covers up to 1920x1200 (2,304,000 px) */
    proto->state = PARSE_WAIT_PREFIX;
    proto->last_flipped_base16 = 0U;
    proto->vram = calloc(1U, DL165_VRAM_SIZE);
    if (!proto->vram) {
        fprintf(stderr, "[dl165] WARNING: failed to allocate 16 MiB virtual VRAM\n");
    }

    dl165_edid_generate(proto->edid, pref_width, pref_height, pref_hz);
}

void dl165_proto_destroy(dl165_proto_t *proto)
{
    if (!proto) {
        return;
    }
    free(proto->vram);
    proto->vram = NULL;
}

int dl165_proto_handle_ep0(dl165_proto_t *proto,
                           uint8_t bmRequestType,
                           uint8_t bRequest,
                           uint16_t wValue,
                           uint16_t wIndex,
                           uint16_t wLength,
                           uint8_t *out_buf,
                           size_t out_cap)
{
    const bool is_in = (bmRequestType & 0x80U) != 0U;
    const uint8_t req_type = (uint8_t)((bmRequestType >> 5) & 0x03U); /* 0=Std, 2=Vendor */

    /*
     * 1. Vendor Firmware Descriptor (Standard GET_DESCRIPTOR, type 0x5F).
     *    Returns 26 bytes with MaxArea (0x0200), MaxWidth (0x0201), and
     *    MaxHeight (0x0202) — accepted by both Linux `udl` and Windows 11.x.
     */
    if (is_in && req_type == 0U && bRequest == DL165_USB_REQ_GET_DESCRIPTOR &&
        ((wValue >> 8) == DL165_DESC_TYPE_VENDOR)) {
        uint8_t desc[DL165_VENDOR_DESC_SIZE];
        build_vendor_desc(proto, desc);

        size_t n = sizeof(desc);
        if (n > wLength) n = wLength;
        if (n > out_cap) n = out_cap;
        memcpy(out_buf, desc, n);
        return (int)n;
    }

    /*
     * 2. Standard Channel Select / Encryption Key (Vendor OUT, bRequest 0x12)
     *    and auxiliary vendor OUT request 0x14.
     */
    if (!is_in && req_type == 2U &&
        (bRequest == DL165_USB_REQ_SELECT_CHANNEL || bRequest == DL165_USB_REQ_UNKNOWN_14)) {
        if (bRequest == DL165_USB_REQ_SELECT_CHANNEL) {
            proto->channel_selected = true;
        }
        return 0;
    }

    /*
     * 3. EDID Read (Vendor IN, bRequest 0x02).
     *    - Linux `udl` (`wIndex = 0x00A1`, `wValue = offset << 8`, `wLength = 2`):
     *        returns [0x00, edid[offset]].
     *    - Windows DisplayLink (`wIndex = 0x10A1`, `wValue = big-endian offset`,
     *        `wLength = count + 1`): returns [0x00, edid[offset..offset+count-1]].
     *    If the requested range extends past the 128-byte EDID block, respond
     *    with status byte 0x01 (NACK = no extension block) and zeroes.
     */
    if (is_in && req_type == 2U && bRequest == DL165_USB_REQ_EDID_READ) {
        if (wLength == 0U || out_cap == 0U) {
            return 0;
        }
        size_t n = (size_t)wLength;
        if (n > out_cap) n = out_cap;
        uint16_t edid_offset = (wIndex == 0x10A1U)
            ? (uint16_t)(((wValue & 0xFFU) << 8) | (wValue >> 8))
            : (uint16_t)(wValue >> 8);
        size_t data_len = n - 1U;
        if ((size_t)edid_offset > DL165_EDID_SIZE ||
            data_len > DL165_EDID_SIZE - (size_t)edid_offset) {
            memset(out_buf, 0, n);
            out_buf[0] = 0x01U; /* NACK / past end of EDID */
            return (int)n;
        }
        out_buf[0] = 0x00U;
        if (data_len > 0U) {
            memcpy(&out_buf[1], &proto->edid[edid_offset], data_len);
        }
        return (int)n;
    }

    /*
     * 4. RAM Write (Vendor OUT, bRequest 0x03, wIndex = start address).
     *    Accept here; `dl165_proto_handle_ep0_out_data()` stores bytes into
     *    `ram_window` (0xC000..0xCFFF) and applies writes to 0xC300..0xC3FF.
     */
    if (!is_in && req_type == 2U && bRequest == DL165_USB_REQ_RAM_WRITE) {
        return 0;
    }

    /*
     * 5. RAM Read (Vendor IN, bRequest 0x04, wIndex = start address).
     *    Backed by `ram_window` (0xC000..0xCFFF); 0xC300..0xC3FF mirrors regs.
     */
    if (is_in && req_type == 2U && bRequest == DL165_USB_REQ_RAM_READ) {
        size_t n = (size_t)wLength;
        if (n > out_cap) n = out_cap;
        for (size_t i = 0U; i < n; i++) {
            uint32_t addr = (uint32_t)wIndex + (uint32_t)i;
            if (addr >= DL165_RAM_WINDOW_BASE &&
                addr < DL165_RAM_WINDOW_BASE + DL165_RAM_WINDOW_SIZE) {
                out_buf[i] = proto->ram_window[addr - DL165_RAM_WINDOW_BASE];
            } else {
                out_buf[i] = 0x00U;
            }
        }
        return (int)n;
    }

    /*
     * 6. Verify 0x5F Vendor Descriptor Checksum (Vendor IN, bRequest 0x05, len 4).
     */
    if (is_in && req_type == 2U && bRequest == DL165_USB_REQ_DESC_VERIFY) {
        uint8_t desc[DL165_VENDOR_DESC_SIZE];
        build_vendor_desc(proto, desc);
        uint32_t csum = compute_vendor_desc_checksum(&desc[2], sizeof(desc) - 2U);
        uint8_t reply[4];
        put_le32_bytes(reply, csum);

        size_t n = sizeof(reply);
        if (n > wLength) n = wLength;
        if (n > out_cap) n = out_cap;
        memcpy(out_buf, reply, n);
        return (int)n;
    }

    /*
     * 7. Device Status / Capabilities (Vendor IN, bRequest 0x06, wLength = 4).
     *    Matches ZeroKVM's verified Windows flags word:
     *      bits 31..30 = 11 (ASIC)
     *      bits 29..28 = 11 (Standalone boot)
     *      bits 18..16 = current blanking mode (`regs[0x1F] & 0x07`)
     *      bits 15..12 = 0x5 (expected by Windows DisplayLink 11.x)
     *      bit  0      = 0 (no reconfiguration required)
     */
    if (is_in && req_type == 2U && bRequest == DL165_USB_REQ_GET_STATUS) {
        uint32_t status = 0xF0005000U |
                          (((uint32_t)proto->regs[DL165_REG_BLANKMODE] & 0x07U) << 16);
        uint8_t reply[4];
        put_le32_bytes(reply, status);

        size_t n = sizeof(reply);
        if (n > wLength) n = wLength;
        if (n > out_cap) n = out_cap;
        memcpy(out_buf, reply, n);
        return (int)n;
    }

    /* Unknown/unhandled control request: caller will stall EP0. */
    return -1;
}

void dl165_proto_handle_ep0_out_data(dl165_proto_t *proto,
                                     uint8_t bRequest,
                                     uint16_t wValue,
                                     uint16_t wIndex,
                                     const uint8_t *data,
                                     size_t len)
{
    (void)wValue;
    if (!proto || !data || len == 0U) {
        return;
    }
    if (bRequest == DL165_USB_REQ_RAM_WRITE) {
        for (size_t i = 0U; i < len; i++) {
            uint32_t addr = (uint32_t)wIndex + (uint32_t)i;
            if (addr >= DL165_RAM_WINDOW_BASE &&
                addr < DL165_RAM_WINDOW_BASE + DL165_RAM_WINDOW_SIZE) {
                proto->ram_window[addr - DL165_RAM_WINDOW_BASE] = data[i];
                if (addr >= 0xC300U && addr <= 0xC3FFU) {
                    apply_register_write(proto, (uint8_t)(addr - 0xC300U), data[i]);
                }
            }
        }
    }
}

/* Process a single byte from the EP1 Bulk OUT stream. */
static void feed_byte(dl165_proto_t *proto, uint8_t b)
{
    switch (proto->state) {
    case PARSE_WAIT_PREFIX:
        if (b == DL165_MSG_BULK) {
            proto->state = PARSE_CMD_OPCODE;
        }
        break;

    case PARSE_CMD_OPCODE:
        if (b == DL165_MSG_BULK) {
            /* Repeated 0xAF bytes are no-op padding at the end of a URB. */
            proto->state = PARSE_CMD_OPCODE;
            break;
        }
        if (b == 0x00U) {
            /* Trailing zero padding byte (used by Windows DisplayLink). */
            proto->state = PARSE_WAIT_PREFIX;
            break;
        }

        proto->cur_opcode = b;
        proto->total_commands++;

        switch (b) {
        case DL165_CMD_WRITEREG:
            proto->state = PARSE_REG_ADDR;
            break;

        case DL165_CMD_SYNC:
            /* 0xAF 0xA0: flush/sync command pipe (no extra payload bytes). */
            proto->state = PARSE_WAIT_PREFIX;
            break;

        case DL165_CMD_MISC40:
            /* 0xAF 0x40 <1-byte arg>: consume argument cleanly without desyncing. */
            proto->skip_bytes_left = 1U;
            proto->state = PARSE_SKIP_BYTES;
            break;

        case DL165_CMD_HUFFMAN_TABLE:
            /* 0xAF 0xE0 <magic:BE32> <pad:BE16> <count:BE16> <count * 9 bytes> */
            proto->huff_hdr_pos = 0U;
            proto->state = PARSE_HUFF_HEADER;
            break;

        case DL165_CMD_WRITERAW8:
        case DL165_CMD_WRITERL8:
        case DL165_CMD_WRITECOPY8:
        case DL165_CMD_WRITERLX8:
        case DL165_CMD_WRITERAW16:
        case DL165_CMD_WRITERL16:
        case DL165_CMD_WRITECOPY16:
        case DL165_CMD_WRITERLX16:
        case DL165_CMD_WRITECOMP8:
        case DL165_CMD_WRITECOMP16:
            proto->state = PARSE_PIX_ADDR2;
            break;

        default:
            /* Unknown opcode — log first 32 and resynchronize on the next 0xAF prefix. */
            proto->unknown_opcodes++;
            if (proto->unknown_opcodes <= 32U) {
                fprintf(stderr, "[dl165] Unknown bulk opcode: 0x%02x (count=%llu)\n",
                        b, (unsigned long long)proto->unknown_opcodes);
            }
            proto->state = PARSE_WAIT_PREFIX;
            break;
        }
        break;

    /* --- 0xAF 0x20 <reg> <val> --- */
    case PARSE_REG_ADDR:
        proto->cur_reg = b;
        proto->state = PARSE_REG_VAL;
        break;

    case PARSE_REG_VAL:
        apply_register_write(proto, proto->cur_reg, b);
        proto->state = PARSE_WAIT_PREFIX;
        break;

    /* --- Shared 4-byte pixel command header: <addr2> <addr1> <addr0> <count> --- */
    case PARSE_PIX_ADDR2:
        proto->cur_addr = ((uint32_t)b << 16);
        proto->state = PARSE_PIX_ADDR1;
        break;

    case PARSE_PIX_ADDR1:
        proto->cur_addr |= ((uint32_t)b << 8);
        proto->state = PARSE_PIX_ADDR0;
        break;

    case PARSE_PIX_ADDR0:
        proto->cur_addr |= (uint32_t)b;
        proto->state = PARSE_PIX_TOTAL_COUNT;
        break;

    case PARSE_PIX_TOTAL_COUNT:
        proto->pixels_left = decode_count_byte(b);
        switch (proto->cur_opcode) {
        case DL165_CMD_WRITERAW8:
            proto->state = PARSE_RAW8_DATA;
            break;
        case DL165_CMD_WRITERL8:
            proto->state = PARSE_RL8_COUNT;
            break;
        case DL165_CMD_WRITECOPY8:
            proto->state = PARSE_COPY8_SRC2;
            break;
        case DL165_CMD_WRITERLX8:
            proto->state = PARSE_RLX8_RAW_COUNT;
            break;
        case DL165_CMD_WRITERAW16:
            proto->state = PARSE_RAW16_HI;
            break;
        case DL165_CMD_WRITERL16:
            proto->state = PARSE_RL16_COUNT;
            break;
        case DL165_CMD_WRITECOPY16:
            proto->state = PARSE_COPY16_SRC2;
            break;
        case DL165_CMD_WRITERLX16:
            proto->state = PARSE_RLX16_RAW_COUNT;
            break;
        case DL165_CMD_WRITECOMP8:
            proto->comp_accum = 0U;
            proto->comp_table_idx = 0U;
            proto->state = PARSE_COMP8_BITS;
            break;
        case DL165_CMD_WRITECOMP16:
            proto->comp_accum = 0U;
            proto->comp_table_idx = 8U;
            proto->state = PARSE_COMP16_BITS;
            break;
        default:
            proto->state = PARSE_WAIT_PREFIX;
            break;
        }
        break;

    /* --- 0x68 WRITERAW16: `pixels_left` raw big-endian RGB565 pixels --- */
    case PARSE_RAW16_HI:
        proto->pixel_hi = b;
        proto->state = PARSE_RAW16_LO;
        break;

    case PARSE_RAW16_LO: {
        uint16_t px = (uint16_t)(((uint16_t)proto->pixel_hi << 8) | b);
        vram_put_pixel(proto, proto->cur_addr, px);
        proto->cur_addr += 2U;
        proto->total_pixels_written++;
        proto->pixels_left--;
        proto->state = (proto->pixels_left > 0U) ? PARSE_RAW16_HI : PARSE_WAIT_PREFIX;
        break;
    }

    /* --- 0x69 WRITERL16: repeated <run_len> <hi> <lo> triples --- */
    case PARSE_RL16_COUNT:
        proto->rl_count = decode_count_byte(b);
        proto->state = PARSE_RL16_HI;
        break;

    case PARSE_RL16_HI:
        proto->pixel_hi = b;
        proto->state = PARSE_RL16_LO;
        break;

    case PARSE_RL16_LO: {
        uint16_t px = (uint16_t)(((uint16_t)proto->pixel_hi << 8) | b);
        uint32_t n = proto->rl_count;
        if (n > proto->pixels_left) {
            n = proto->pixels_left;
        }
        vram_fill_pixels(proto, proto->cur_addr, px, n);
        proto->cur_addr += n * 2U;
        proto->total_pixels_written += n;
        proto->pixels_left -= n;
        proto->state = (proto->pixels_left > 0U) ? PARSE_RL16_COUNT : PARSE_WAIT_PREFIX;
        break;
    }

    /* --- 0x6A WRITECOPY16: copy `pixels_left` pixels from 24-bit src_addr --- */
    case PARSE_COPY16_SRC2:
        proto->src_addr = ((uint32_t)b << 16);
        proto->state = PARSE_COPY16_SRC1;
        break;

    case PARSE_COPY16_SRC1:
        proto->src_addr |= ((uint32_t)b << 8);
        proto->state = PARSE_COPY16_SRC0;
        break;

    case PARSE_COPY16_SRC0:
        proto->src_addr |= (uint32_t)b;
        vram_copy_pixels(proto, proto->cur_addr, proto->src_addr, proto->pixels_left);
        proto->total_pixels_written += proto->pixels_left;
        proto->pixels_left = 0U;
        proto->state = PARSE_WAIT_PREFIX;
        break;

    /*
     * --- 0x6B WRITERLX16 (Linux `udl_compress_hline16` format) ---
     *
     * Alternating spans until `pixels_left == 0`:
     *   1. `raw_count` byte (0 -> 256) followed by `raw_count` BE16 pixels.
     *   2. If `pixels_left > 0` after the raw span: a `repeat_count` byte
     *      (0 -> 256) that repeats the LAST raw pixel `repeat_count` more times.
     *   3. If `pixels_left > 0` after the repeat: loop back to step 1!
     */
    case PARSE_RLX16_RAW_COUNT:
        proto->span_left = decode_count_byte(b);
        if (proto->span_left > proto->pixels_left) {
            proto->span_left = proto->pixels_left;
        }
        proto->state = PARSE_RLX16_RAW_HI;
        break;

    case PARSE_RLX16_RAW_HI:
        proto->pixel_hi = b;
        proto->state = PARSE_RLX16_RAW_LO;
        break;

    case PARSE_RLX16_RAW_LO: {
        uint16_t px = (uint16_t)(((uint16_t)proto->pixel_hi << 8) | b);
        vram_put_pixel(proto, proto->cur_addr, px);
        proto->last_pixel = px;
        proto->cur_addr += 2U;
        proto->total_pixels_written++;
        proto->pixels_left--;
        proto->span_left--;

        if (proto->span_left > 0U) {
            proto->state = PARSE_RLX16_RAW_HI;
        } else if (proto->pixels_left > 0U) {
            proto->state = PARSE_RLX16_REPEAT_COUNT;
        } else {
            proto->state = PARSE_WAIT_PREFIX;
        }
        break;
    }

    case PARSE_RLX16_REPEAT_COUNT: {
        uint32_t rep = decode_count_byte(b);
        if (rep > proto->pixels_left) {
            rep = proto->pixels_left;
        }
        vram_fill_pixels(proto, proto->cur_addr, proto->last_pixel, rep);
        proto->cur_addr += rep * 2U;
        proto->total_pixels_written += rep;
        proto->pixels_left -= rep;

        proto->state = (proto->pixels_left > 0U) ? PARSE_RLX16_RAW_COUNT : PARSE_WAIT_PREFIX;
        break;
    }

    /* --- 0x60..0x63: 8-bit plane commands (consume cleanly to preserve sync) --- */
    case PARSE_RAW8_DATA:
        proto->pixels_left--;
        proto->state = (proto->pixels_left > 0U) ? PARSE_RAW8_DATA : PARSE_WAIT_PREFIX;
        break;

    case PARSE_RL8_COUNT:
        proto->rl_count = decode_count_byte(b);
        proto->state = PARSE_RL8_VAL;
        break;

    case PARSE_RL8_VAL: {
        uint32_t n = proto->rl_count;
        if (n > proto->pixels_left) {
            n = proto->pixels_left;
        }
        proto->pixels_left -= n;
        proto->state = (proto->pixels_left > 0U) ? PARSE_RL8_COUNT : PARSE_WAIT_PREFIX;
        break;
    }

    case PARSE_COPY8_SRC2:
        proto->state = PARSE_COPY8_SRC1;
        break;

    case PARSE_COPY8_SRC1:
        proto->state = PARSE_COPY8_SRC0;
        break;

    case PARSE_COPY8_SRC0:
        proto->pixels_left = 0U;
        proto->state = PARSE_WAIT_PREFIX;
        break;

    case PARSE_RLX8_RAW_COUNT:
        proto->span_left = decode_count_byte(b);
        if (proto->span_left > proto->pixels_left) {
            proto->span_left = proto->pixels_left;
        }
        proto->state = PARSE_RLX8_RAW_VAL;
        break;

    case PARSE_RLX8_RAW_VAL:
        proto->pixels_left--;
        proto->span_left--;
        if (proto->span_left > 0U) {
            proto->state = PARSE_RLX8_RAW_VAL;
        } else if (proto->pixels_left > 0U) {
            proto->state = PARSE_RLX8_REPEAT_COUNT;
        } else {
            proto->state = PARSE_WAIT_PREFIX;
        }
        break;

    case PARSE_RLX8_REPEAT_COUNT: {
        uint32_t rep = decode_count_byte(b);
        if (rep > proto->pixels_left) {
            rep = proto->pixels_left;
        }
        proto->pixels_left -= rep;
        proto->state = (proto->pixels_left > 0U) ? PARSE_RLX8_RAW_COUNT : PARSE_WAIT_PREFIX;
        break;
    }

    /*
     * --- 0x70 WRITECOMP8: skip Huffman-compressed 8-bit plane bits cleanly ---
     */
    case PARSE_COMP8_BITS:
        if (proto->huff_entry_count == 0U || proto->comp_table_idx >= proto->huff_entry_count) {
            proto->state = PARSE_WAIT_PREFIX;
            break;
        }
        for (uint8_t bit_pos = 0U; bit_pos < 8U && proto->pixels_left > 0U; bit_pos++) {
            uint8_t bit = (uint8_t)((b >> bit_pos) & 1U);
            uint16_t next = proto->huff_table[proto->comp_table_idx][bit].jump;
            proto->comp_table_idx = next;
            if (next == 0U) {
                proto->pixels_left--;
            } else if (next >= proto->huff_entry_count) {
                proto->state = PARSE_WAIT_PREFIX;
                return;
            }
        }
        if (proto->pixels_left == 0U) {
            proto->state = PARSE_WAIT_PREFIX;
        }
        break;

    /*
     * --- 0x78 WRITECOMP16: Windows DisplayLink Huffman-compressed RGB565 ---
     *
     * Walks the binary Huffman tree loaded by `0xAF 0xE0` starting at node 8.
     * Bits are read LSB-first from each byte. Every edge adds a 16-bit delta
     * to `comp_accum`; reaching `jump == 0` emits the accumulated RGB565 pixel
     * and resets `comp_table_idx` back to 8. Remaining bits in the last byte
     * after `pixels_left == 0` are padding and discarded.
     */
    case PARSE_COMP16_BITS:
        if (proto->huff_entry_count == 0U || proto->comp_table_idx >= proto->huff_entry_count) {
            proto->state = PARSE_WAIT_PREFIX;
            break;
        }
        for (uint8_t bit_pos = 0U; bit_pos < 8U && proto->pixels_left > 0U; bit_pos++) {
            uint8_t bit = (uint8_t)((b >> bit_pos) & 1U);
            dl165_huff_branch_t br = proto->huff_table[proto->comp_table_idx][bit];
            proto->comp_accum = (uint16_t)(proto->comp_accum + br.color);
            if (br.jump == 0U) {
                vram_put_pixel(proto, proto->cur_addr, proto->comp_accum);
                proto->cur_addr += 2U;
                proto->total_pixels_written++;
                proto->pixels_left--;
                proto->comp_table_idx = 8U;
            } else if (br.jump < proto->huff_entry_count) {
                proto->comp_table_idx = br.jump;
            } else {
                proto->state = PARSE_WAIT_PREFIX;
                return;
            }
        }
        if (proto->pixels_left == 0U) {
            proto->state = PARSE_WAIT_PREFIX;
        }
        break;

    /* --- 0xAF 0xE0 <magic:BE32> <pad:BE16> <count:BE16> <count * 9 bytes> --- */
    case PARSE_HUFF_HEADER:
        proto->huff_hdr[proto->huff_hdr_pos++] = b;
        if (proto->huff_hdr_pos == 8U) {
            uint16_t entry_count = (uint16_t)(((uint16_t)proto->huff_hdr[6] << 8) |
                                              (uint16_t)proto->huff_hdr[7]);
            if (entry_count == 0U) {
                proto->huff_entry_count = 0U;
                proto->state = PARSE_WAIT_PREFIX;
            } else if (entry_count <= DL165_HUFF_MAX_ENTRIES) {
                proto->huff_entry_count = entry_count;
                proto->huff_cur_entry = 0U;
                proto->huff_entry_pos = 0U;
                proto->state = PARSE_HUFF_ENTRIES;
                fprintf(stderr, "[dl165] Loading Huffman table (%u entries)...\n",
                        entry_count);
            } else {
                /* Guard against bogus huge counts by skipping safely. */
                uint32_t safe_count = (entry_count > 4096U) ? 0U : (uint32_t)entry_count;
                proto->huff_entry_count = 0U;
                proto->skip_bytes_left = safe_count * 9U;
                proto->state = (proto->skip_bytes_left > 0U) ? PARSE_SKIP_BYTES : PARSE_WAIT_PREFIX;
            }
        }
        break;

    case PARSE_HUFF_ENTRIES:
        proto->huff_entry_buf[proto->huff_entry_pos++] = b;
        if (proto->huff_entry_pos == 9U) {
            const uint8_t *e = proto->huff_entry_buf;
            uint16_t color_a = (uint16_t)(((uint16_t)e[0] << 8) | e[1]);
            uint16_t jump_a  = (uint16_t)((((uint16_t)e[3] & 0x1FU) << 4) | ((uint16_t)e[4] >> 4));
            uint16_t color_b = (uint16_t)(((uint16_t)e[5] << 8) | e[6]);
            uint16_t jump_b  = (uint16_t)((((uint16_t)e[8] & 0x1FU) << 4) | ((uint16_t)e[4] & 0x0FU));

            if (jump_a >= proto->huff_entry_count) jump_a = 0U;
            if (jump_b >= proto->huff_entry_count) jump_b = 0U;

            proto->huff_table[proto->huff_cur_entry][0].color = color_a;
            proto->huff_table[proto->huff_cur_entry][0].jump  = jump_a;
            proto->huff_table[proto->huff_cur_entry][1].color = color_b;
            proto->huff_table[proto->huff_cur_entry][1].jump  = jump_b;

            proto->huff_entry_pos = 0U;
            proto->huff_cur_entry++;
            if (proto->huff_cur_entry >= proto->huff_entry_count) {
                proto->state = PARSE_WAIT_PREFIX;
            }
        }
        break;

    case PARSE_SKIP_BYTES:
        if (proto->skip_bytes_left > 0U) {
            proto->skip_bytes_left--;
        }
        if (proto->skip_bytes_left == 0U) {
            proto->state = PARSE_WAIT_PREFIX;
        }
        break;
    }
}

void dl165_proto_feed_bulk(dl165_proto_t *proto, const uint8_t *data, size_t len)
{
    proto->total_bulk_bytes += len;
    for (size_t i = 0; i < len; i++) {
        feed_byte(proto, data[i]);
    }
}
