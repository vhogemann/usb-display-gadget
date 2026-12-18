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
#include <string.h>

/*
 * In DisplayLink commands, a 1-byte pixel count of 0 means 256 pixels
 * (because a 0-pixel write would be useless, this gives range 1..256).
 */
static inline uint32_t decode_count_byte(uint8_t b)
{
    return (b == 0U) ? 256U : (uint32_t)b;
}

/* Translate a 24-bit device address into an offset relative to base16_addr. */
static inline uint32_t fb_offset(const dl165_proto_t *proto, uint32_t dev_addr)
{
    return (dev_addr >= proto->base16_addr) ? (dev_addr - proto->base16_addr) : dev_addr;
}

/*
 * Handle a single DisplayLink register write (`0xAF 0x20 <reg> <val>`).
 *
 * Linux `udl_modeset.c` writes timing & resolution registers while register
 * 0xFF is unlocked (0xFF), then writes 0x00 to register 0xFF to commit
 * ("lock") the new video mode.
 */
static void apply_register_write(dl165_proto_t *proto, uint8_t reg, uint8_t val)
{
    proto->regs[reg] = val;

    switch (reg) {
    case DL165_REG_BASE16_ADDR2:
    case DL165_REG_BASE16_ADDR1:
    case DL165_REG_BASE16_ADDR0:
        proto->base16_addr = ((uint32_t)proto->regs[DL165_REG_BASE16_ADDR2] << 16) |
                             ((uint32_t)proto->regs[DL165_REG_BASE16_ADDR1] << 8)  |
                             ((uint32_t)proto->regs[DL165_REG_BASE16_ADDR0]);
        break;

    case DL165_REG_BLANKMODE: {
        /* 0x00 = display ON/visible; non-zero = blanked or powered down. */
        bool want_blank = (val != 0x00U);
        if (want_blank && proto->fb->pixels &&
            proto->fb->width > 0U && proto->fb->height > 0U) {
            /* Clear stored pixels so stale content cannot flash back on unblank. */
            memset(proto->fb->pixels, 0,
                   (size_t)proto->fb->width * (size_t)proto->fb->height * sizeof(uint16_t));
        }
        if (proto->fb->blanked != want_blank || want_blank) {
            proto->fb->blanked = want_blank;
            /* Mark the whole framebuffer dirty so renderers present the blanked frame right away. */
            proto->fb->has_dirty = true;
            proto->fb->dirty_x1 = 0U;
            proto->fb->dirty_y1 = 0U;
            proto->fb->dirty_x2 = proto->fb->width;
            proto->fb->dirty_y2 = proto->fb->height;
        }
        break;
    }

    case DL165_REG_VIDREG_LOCK:
        /* When host locks video registers (val == 0x00), apply the new HxV mode. */
        if (val == 0x00U) {
            uint32_t w = ((uint32_t)proto->regs[DL165_REG_HPIXELS_HI] << 8) |
                         ((uint32_t)proto->regs[DL165_REG_HPIXELS_LO]);
            uint32_t h = ((uint32_t)proto->regs[DL165_REG_VPIXELS_HI] << 8) |
                         ((uint32_t)proto->regs[DL165_REG_VPIXELS_LO]);

            if (w >= 320U && w <= DL165_MAX_WIDTH &&
                h >= 240U && h <= DL165_MAX_HEIGHT) {
                if (w != proto->fb->width || h != proto->fb->height) {
                    fprintf(stderr, "[dl165] Modeset committed: %ux%u (base16=0x%06x)\n",
                            w, h, proto->base16_addr);
                    dl165_fb_resize(proto->fb, w, h);
                }
            }
        }
        break;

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

    dl165_edid_generate(proto->edid, pref_width, pref_height, pref_hz);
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
     *    See Linux udl_main.c: udl_parse_vendor_descriptor().
     *
     *    Layout (13 bytes, including 1 trailing pad byte because kernel checks
     *    `pos >= end - len` instead of `pos > end - len`!):
     *      [0]     = 13 (total length)
     *      [1]     = 0x5F (vendor descriptor type)
     *      [2..3]  = 0x01, 0x00 (version 1)
     *      [4]     = 11 (total length - 2)
     *      [5..6]  = 0x00, 0x02 (key 0x0200 = sku_pixel_limit, LE16)
     *      [7]     = 4 (value length in bytes)
     *      [8..11] = sku_pixel_limit (LE32)
     *      [12]    = 0x00 (trailing pad byte)
     */
    if (is_in && req_type == 0U && bRequest == DL165_USB_REQ_GET_DESCRIPTOR &&
        ((wValue >> 8) == DL165_DESC_TYPE_VENDOR)) {
        uint8_t desc[13];
        desc[0]  = sizeof(desc);
        desc[1]  = DL165_DESC_TYPE_VENDOR;
        desc[2]  = 0x01U;
        desc[3]  = 0x00U;
        desc[4]  = (uint8_t)(sizeof(desc) - 2U);
        desc[5]  = 0x00U;
        desc[6]  = 0x02U;
        desc[7]  = 0x04U;
        desc[8]  = (uint8_t)((proto->sku_pixel_limit >>  0) & 0xFFU);
        desc[9]  = (uint8_t)((proto->sku_pixel_limit >>  8) & 0xFFU);
        desc[10] = (uint8_t)((proto->sku_pixel_limit >> 16) & 0xFFU);
        desc[11] = (uint8_t)((proto->sku_pixel_limit >> 24) & 0xFFU);
        desc[12] = 0x00U;

        size_t n = sizeof(desc);
        if (n > wLength) n = wLength;
        if (n > out_cap) n = out_cap;
        memcpy(out_buf, desc, n);
        return (int)n;
    }

    /*
     * 2. Standard Channel Select (Vendor OUT, bRequest 0x12).
     *    Host sends a fixed 16-byte null-key sequence before starting bulk URBs.
     *    See Linux udl_main.c: udl_select_std_channel().
     */
    if (!is_in && req_type == 2U && bRequest == DL165_USB_REQ_SELECT_CHANNEL) {
        proto->channel_selected = true;
        return 0;
    }

    /*
     * 3. EDID Read (Vendor IN, bRequest 0x02, wIndex 0xA1, wValue = offset << 8).
     *    Host reads 2 bytes per EDID byte:
     *      byte[0] = status (0x00 = OK)
     *      byte[1] = edid[offset]
     *    See Linux udl_edid.c: udl_read_edid_block().
     */
    if (is_in && req_type == 2U && bRequest == DL165_USB_REQ_EDID_READ) {
        (void)wIndex;
        uint16_t edid_offset = (uint16_t)(wValue >> 8);
        uint8_t reply[2];
        reply[0] = 0x00U;
        reply[1] = (edid_offset < DL165_EDID_SIZE) ? proto->edid[edid_offset] : 0x00U;

        size_t n = sizeof(reply);
        if (n > wLength) n = wLength;
        if (n > out_cap) n = out_cap;
        memcpy(out_buf, reply, n);
        return (int)n;
    }

    /* Unknown/unhandled control request: caller will stall EP0. */
    return -1;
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
            /* 0xAF 0xE0 <magic:BE32> <count:BE32> <count * 9 bytes>: skip table cleanly. */
            proto->huff_hdr_pos = 0U;
            proto->state = PARSE_HUFF_HEADER;
            break;

        case DL165_CMD_WRITERAW16:
        case DL165_CMD_WRITERL16:
        case DL165_CMD_WRITECOPY16:
        case DL165_CMD_WRITERLX16:
            proto->state = PARSE_PIX_ADDR2;
            break;

        default:
            /* Unknown opcode — resynchronize on the next 0xAF prefix. */
            proto->unknown_opcodes++;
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
        dl165_fb_put_pixel_at_byte_addr(proto->fb, fb_offset(proto, proto->cur_addr), px);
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
        dl165_fb_fill_at_byte_addr(proto->fb, fb_offset(proto, proto->cur_addr), px, n);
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
        dl165_fb_copy_pixels(proto->fb,
                             fb_offset(proto, proto->cur_addr),
                             fb_offset(proto, proto->src_addr),
                             proto->pixels_left);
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
        dl165_fb_put_pixel_at_byte_addr(proto->fb, fb_offset(proto, proto->cur_addr), px);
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
        dl165_fb_fill_at_byte_addr(proto->fb, fb_offset(proto, proto->cur_addr),
                                   proto->last_pixel, rep);
        proto->cur_addr += rep * 2U;
        proto->total_pixels_written += rep;
        proto->pixels_left -= rep;

        proto->state = (proto->pixels_left > 0U) ? PARSE_RLX16_RAW_COUNT : PARSE_WAIT_PREFIX;
        break;
    }

    /* --- 0xAF 0xE0 <magic:BE32> <count:BE32> <count * 9 bytes> --- */
    case PARSE_HUFF_HEADER:
        proto->huff_hdr[proto->huff_hdr_pos++] = b;
        if (proto->huff_hdr_pos == 8U) {
            uint32_t entry_count = ((uint32_t)proto->huff_hdr[4] << 24) |
                                   ((uint32_t)proto->huff_hdr[5] << 16) |
                                   ((uint32_t)proto->huff_hdr[6] <<  8) |
                                   ((uint32_t)proto->huff_hdr[7]);
            /* Guard against bogus huge counts (standard table is 512 entries = 4608 B). */
            if (entry_count > 4096U) {
                entry_count = 0U;
            }
            proto->skip_bytes_left = entry_count * 9U;
            proto->state = (proto->skip_bytes_left > 0U) ? PARSE_SKIP_BYTES : PARSE_WAIT_PREFIX;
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
