/*
 * dl165_vram.c — DisplayLink 16 MiB virtual VRAM, register handling & lifecycle.
 *
 * Manages the 16 MiB shadow VRAM space (supporting Windows DisplayLink's
 * double-buffered front/back page flips), video register writes (`0xAF 0x20`
 * and EP0 RAM window `0xC300..0xC3FF`), and `dl165_proto_init`/`destroy`.
 */

#include "dl165_internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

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

void dl165_vram_fill_pixels(dl165_proto_t *proto, uint32_t dev_addr,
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
        if (dl165_addr_in_front_window(proto, a)) {
            dl165_fb_put_pixel_at_byte_addr(proto->fb, dl165_fb_offset(proto, a), rgb565);
        }
    }
}

void dl165_vram_copy_pixels(dl165_proto_t *proto, uint32_t dst_addr,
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
                if (dl165_addr_in_front_window(proto, a)) {
                    uint16_t px = (uint16_t)((uint16_t)proto->vram[a] |
                                             ((uint16_t)proto->vram[a + 1U] << 8));
                    dl165_fb_put_pixel_at_byte_addr(proto->fb, dl165_fb_offset(proto, a), px);
                }
            }
        }
    } else if (proto->fb) {
        dl165_fb_copy_pixels(proto->fb,
                             dl165_fb_offset(proto, dst_addr),
                             dl165_fb_offset(proto, src_addr),
                             count);
    }
}

/*
 * Handle a single DisplayLink register write (`0xAF 0x20 <reg> <val>`).
 *
 * Linux `udl_modeset.c` writes timing & resolution registers while register
 * 0xFF is unlocked (0xFF), then writes 0x00 to register 0xFF to commit.
 * Windows DisplayLink may commit using a non-zero write to 0xFF as well, so
 * we apply valid HxV modes whenever register 0xFF is written.
 */
void dl165_apply_register_write(dl165_proto_t *proto, uint8_t reg, uint8_t val)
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
