/*
 * dl165_huffman.c — DisplayLink DL-1x5 Huffman table loader & bit-stream decoder.
 *
 * Used by Windows 11 DisplayLink (`11.5+`):
 *   - `0xAF 0xE0`: uploads up to 512 binary-tree nodes (9 bytes per node)
 *   - `0xAF 0x70` (WRITECOMP8): skips 8-bit low-plane Huffman bits cleanly
 *   - `0xAF 0x78` (WRITECOMP16): LSB-first delta RGB565 pixel decompression
 */

#include "dl165_internal.h"

#include <stdio.h>

/*
 * `0x70 WRITECOMP8`: skip Huffman-compressed 8-bit plane bits cleanly so the
 * stream stays synchronized in 24-bit color modes.
 */
void dl165_huff_feed_comp8_byte(dl165_proto_t *proto, uint8_t b)
{
    if (proto->huff_entry_count == 0U || proto->comp_table_idx >= proto->huff_entry_count) {
        proto->state = PARSE_WAIT_PREFIX;
        return;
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
}

/*
 * `0x78 WRITECOMP16`: Windows DisplayLink Huffman-compressed RGB565.
 *
 * Walks the binary Huffman tree loaded by `0xAF 0xE0` starting at node 8.
 * Bits are read LSB-first from each byte. Every edge adds a 16-bit delta
 * to `comp_accum`; reaching `jump == 0` emits the accumulated RGB565 pixel
 * and resets `comp_table_idx` back to 8. Remaining bits in the last byte
 * after `pixels_left == 0` are padding and discarded.
 */
void dl165_huff_feed_comp16_byte(dl165_proto_t *proto, uint8_t b)
{
    if (proto->huff_entry_count == 0U || proto->comp_table_idx >= proto->huff_entry_count) {
        proto->state = PARSE_WAIT_PREFIX;
        return;
    }
    for (uint8_t bit_pos = 0U; bit_pos < 8U && proto->pixels_left > 0U; bit_pos++) {
        uint8_t bit = (uint8_t)((b >> bit_pos) & 1U);
        dl165_huff_branch_t br = proto->huff_table[proto->comp_table_idx][bit];
        proto->comp_accum = (uint16_t)(proto->comp_accum + br.color);
        if (br.jump == 0U) {
            dl165_vram_put_pixel(proto, proto->cur_addr, proto->comp_accum);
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
}

/* `0xAF 0xE0 <magic:BE32> <pad:BE16> <count:BE16> <count * 9 bytes>` header. */
void dl165_huff_feed_header_byte(dl165_proto_t *proto, uint8_t b)
{
    proto->huff_hdr[proto->huff_hdr_pos++] = b;
    if (proto->huff_hdr_pos < 8U) {
        return;
    }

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
        fprintf(stderr, "[dl165] Loading Huffman table (%u entries)...\n", entry_count);
    } else {
        /* Guard against bogus huge counts by skipping safely. */
        uint32_t safe_count = (entry_count > 4096U) ? 0U : (uint32_t)entry_count;
        proto->huff_entry_count = 0U;
        proto->skip_bytes_left = safe_count * 9U;
        proto->state = (proto->skip_bytes_left > 0U) ? PARSE_SKIP_BYTES : PARSE_WAIT_PREFIX;
    }
}

/* Consume 9-byte packed binary-tree entries for `0xAF 0xE0`. */
void dl165_huff_feed_entry_byte(dl165_proto_t *proto, uint8_t b)
{
    proto->huff_entry_buf[proto->huff_entry_pos++] = b;
    if (proto->huff_entry_pos < 9U) {
        return;
    }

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
