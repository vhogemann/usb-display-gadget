/*
 * dl165_internal.h — Private helpers shared across the `core/dl165_*.c` modules.
 *
 * Not part of the public API (`dl165_proto.h`). Hot per-pixel VRAM helpers
 * live here as `static inline` so splitting `dl165_proto.c` into focused
 * translation units (VRAM/registers, EP0, Huffman, bulk FSM) adds zero
 * function-call overhead in the pixel inner loop.
 */

#ifndef DL165_INTERNAL_H
#define DL165_INTERNAL_H

#include "dl165_proto.h"

/*
 * Translate a 24-bit device address inside the active front window into a
 * packed RGB565 byte offset inside `fb`. Returns `fb->pixel_cap * 2` if
 * outside the active front window or inside stride padding.
 */
static inline uint32_t dl165_fb_offset(const dl165_proto_t *proto, uint32_t dev_addr)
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

static inline bool dl165_addr_in_front_window(const dl165_proto_t *proto, uint32_t dev_addr)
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

static inline void dl165_vram_put_pixel(dl165_proto_t *proto, uint32_t dev_addr, uint16_t rgb565)
{
    if (proto->vram && dev_addr <= DL165_VRAM_SIZE - 2U) {
        proto->vram[dev_addr]      = (uint8_t)(rgb565 & 0xFFU);
        proto->vram[dev_addr + 1U] = (uint8_t)((rgb565 >> 8) & 0xFFU);
    }
    if (dl165_addr_in_front_window(proto, dev_addr)) {
        dl165_fb_put_pixel_at_byte_addr(proto->fb, dl165_fb_offset(proto, dev_addr), rgb565);
    }
}

/* Implemented in core/dl165_vram.c */
void dl165_vram_fill_pixels(dl165_proto_t *proto, uint32_t dev_addr,
                            uint16_t rgb565, uint32_t count);
void dl165_vram_copy_pixels(dl165_proto_t *proto, uint32_t dst_addr,
                            uint32_t src_addr, uint32_t count);
void dl165_apply_register_write(dl165_proto_t *proto, uint8_t reg, uint8_t val);

/* Implemented in core/dl165_huffman.c */
void dl165_huff_feed_header_byte(dl165_proto_t *proto, uint8_t b);
void dl165_huff_feed_entry_byte(dl165_proto_t *proto, uint8_t b);
void dl165_huff_feed_comp8_byte(dl165_proto_t *proto, uint8_t b);
void dl165_huff_feed_comp16_byte(dl165_proto_t *proto, uint8_t b);

#endif /* DL165_INTERNAL_H */
