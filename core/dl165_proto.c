/*
 * dl165_proto.c — DisplayLink DL-165 (`udl`) EP1 bulk `0xAF` stream FSM.
 *
 * Byte-order note:
 *   Linux `udl_transfer.c` sends 16-bit RGB565 pixels in BIG-ENDIAN order
 *   (high byte first, low byte second):
 *       bit 15..11 = Red (5 bits)
 *       bit 10..5  = Green (6 bits)
 *       bit  4..0  = Blue (5 bits)
 *   We reconstruct each uint16_t in host (little-endian) byte order as
 *       ((uint16_t)hi << 8) | lo
 *   so SDL2 (`SDL_PIXELFORMAT_RGB565`) and ANativeWindow (`WINDOW_FORMAT_RGB_565`)
 *   can display the framebuffer directly with zero extra conversion.
 *
 * Related modules in `core/`:
 *   - `dl165_vram.c`    — 16 MiB virtual VRAM, registers, init/destroy
 *   - `dl165_ep0.c`     — USB EP0 control request handlers (Linux + Windows)
 *   - `dl165_huffman.c` — `0xAF 0xE0` Huffman table loader & `0x70`/`0x78` decoder
 */

#include "dl165_internal.h"

#include <stdio.h>

/*
 * In DisplayLink commands, a 1-byte pixel count of 0 means 256 pixels
 * (because a 0-pixel write would be useless, this gives range 1..256).
 */
static inline uint32_t decode_count_byte(uint8_t b)
{
    return (b == 0U) ? 256U : (uint32_t)b;
}

/* Dispatch opcode byte immediately following a `0xAF` command prefix. */
static void handle_opcode_byte(dl165_proto_t *proto, uint8_t b)
{
    if (b == DL165_MSG_BULK) {
        /* Repeated 0xAF bytes are no-op padding at the end of a URB. */
        proto->state = PARSE_CMD_OPCODE;
        return;
    }
    if (b == 0x00U) {
        /* Trailing zero padding byte (used by Windows DisplayLink). */
        proto->state = PARSE_WAIT_PREFIX;
        return;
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
}

/* Dispatch to the payload parser after the shared 4-byte pixel header finishes. */
static void begin_pixel_payload(dl165_proto_t *proto, uint8_t count_byte)
{
    proto->pixels_left = decode_count_byte(count_byte);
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
        handle_opcode_byte(proto, b);
        break;

    /* --- 0xAF 0x20 <reg> <val> --- */
    case PARSE_REG_ADDR:
        proto->cur_reg = b;
        proto->state = PARSE_REG_VAL;
        break;

    case PARSE_REG_VAL:
        dl165_apply_register_write(proto, proto->cur_reg, b);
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
        begin_pixel_payload(proto, b);
        break;

    /* --- 0x68 WRITERAW16: `pixels_left` raw big-endian RGB565 pixels --- */
    case PARSE_RAW16_HI:
        proto->pixel_hi = b;
        proto->state = PARSE_RAW16_LO;
        break;

    case PARSE_RAW16_LO: {
        uint16_t px = (uint16_t)(((uint16_t)proto->pixel_hi << 8) | b);
        dl165_vram_put_pixel(proto, proto->cur_addr, px);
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
        dl165_vram_fill_pixels(proto, proto->cur_addr, px, n);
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
        dl165_vram_copy_pixels(proto, proto->cur_addr, proto->src_addr, proto->pixels_left);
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
        dl165_vram_put_pixel(proto, proto->cur_addr, px);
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
        dl165_vram_fill_pixels(proto, proto->cur_addr, proto->last_pixel, rep);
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

    /* --- 0x70 / 0x78 / 0xE0: Huffman table & bit-stream compression --- */
    case PARSE_COMP8_BITS:
        dl165_huff_feed_comp8_byte(proto, b);
        break;

    case PARSE_COMP16_BITS:
        dl165_huff_feed_comp16_byte(proto, b);
        break;

    case PARSE_HUFF_HEADER:
        dl165_huff_feed_header_byte(proto, b);
        break;

    case PARSE_HUFF_ENTRIES:
        dl165_huff_feed_entry_byte(proto, b);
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
