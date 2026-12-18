/*
 * framebuffer.c — Linear RGB565 video memory & dirty-rectangle tracking.
 *
 * DisplayLink addresses pixels by a 24-bit *byte offset* into 16bpp video RAM:
 *   pixel_index = byte_addr / 2
 *   x = pixel_index % width
 *   y = pixel_index / width
 */

#include "framebuffer.h"
#include <string.h>

/* Expand the dirty rectangle to include the range of pixels [first_idx .. last_idx]. */
static void mark_dirty_range(dl165_fb_t *fb, uint32_t first_idx, uint32_t count)
{
    if (count == 0 || fb->width == 0 || fb->height == 0) {
        return;
    }

    uint32_t last_idx = first_idx + count - 1U;
    uint32_t y1 = first_idx / fb->width;
    uint32_t y2 = (last_idx / fb->width) + 1U;

    uint32_t x1;
    uint32_t x2;
    if (y1 + 1U == y2) {
        /* Entire write stayed on one scanline — keep tight horizontal bounds. */
        x1 = first_idx % fb->width;
        x2 = (last_idx % fb->width) + 1U;
    } else {
        /* Write wrapped across multiple scanlines — mark full width. */
        x1 = 0;
        x2 = fb->width;
    }

    if (y2 > fb->height) {
        y2 = fb->height;
    }

    if (!fb->has_dirty) {
        fb->has_dirty = true;
        fb->dirty_x1 = x1;
        fb->dirty_y1 = y1;
        fb->dirty_x2 = x2;
        fb->dirty_y2 = y2;
    } else {
        if (x1 < fb->dirty_x1) fb->dirty_x1 = x1;
        if (y1 < fb->dirty_y1) fb->dirty_y1 = y1;
        if (x2 > fb->dirty_x2) fb->dirty_x2 = x2;
        if (y2 > fb->dirty_y2) fb->dirty_y2 = y2;
    }
}

void dl165_fb_init(dl165_fb_t *fb, uint16_t *pixel_storage, size_t pixel_cap,
                   uint32_t initial_width, uint32_t initial_height)
{
    memset(fb, 0, sizeof(*fb));
    fb->pixels = pixel_storage;
    fb->pixel_cap = pixel_cap;
    dl165_fb_resize(fb, initial_width, initial_height);
}

void dl165_fb_resize(dl165_fb_t *fb, uint32_t width, uint32_t height)
{
    if (width == 0 || height == 0) {
        return;
    }
    if ((size_t)width * (size_t)height > fb->pixel_cap) {
        return;
    }

    fb->width = width;
    fb->height = height;
    memset(fb->pixels, 0, (size_t)width * (size_t)height * sizeof(uint16_t));

    fb->has_dirty = true;
    fb->dirty_x1 = 0;
    fb->dirty_y1 = 0;
    fb->dirty_x2 = width;
    fb->dirty_y2 = height;
}

void dl165_fb_put_pixel_at_byte_addr(dl165_fb_t *fb, uint32_t byte_addr, uint16_t rgb565)
{
    uint32_t idx = byte_addr >> 1; /* 2 bytes per RGB565 pixel */
    uint32_t max_pixels = fb->width * fb->height;
    if (idx >= max_pixels || idx >= fb->pixel_cap) {
        return;
    }

    fb->pixels[idx] = rgb565;
    mark_dirty_range(fb, idx, 1U);
}

void dl165_fb_fill_at_byte_addr(dl165_fb_t *fb, uint32_t byte_addr,
                                uint16_t rgb565, uint32_t count)
{
    uint32_t idx = byte_addr >> 1;
    uint32_t max_pixels = fb->width * fb->height;
    if (max_pixels > fb->pixel_cap) {
        max_pixels = (uint32_t)fb->pixel_cap;
    }
    if (idx >= max_pixels || count == 0) {
        return;
    }

    if (idx + count > max_pixels) {
        count = max_pixels - idx;
    }

    for (uint32_t i = 0; i < count; i++) {
        fb->pixels[idx + i] = rgb565;
    }
    mark_dirty_range(fb, idx, count);
}

void dl165_fb_copy_pixels(dl165_fb_t *fb, uint32_t dst_byte_addr,
                          uint32_t src_byte_addr, uint32_t count)
{
    uint32_t dst_idx = dst_byte_addr >> 1;
    uint32_t src_idx = src_byte_addr >> 1;
    uint32_t max_pixels = fb->width * fb->height;
    if (max_pixels > fb->pixel_cap) {
        max_pixels = (uint32_t)fb->pixel_cap;
    }
    if (count == 0 || dst_idx >= max_pixels || src_idx >= max_pixels) {
        return;
    }

    if (dst_idx + count > max_pixels) {
        count = max_pixels - dst_idx;
    }
    if (src_idx + count > max_pixels) {
        count = max_pixels - src_idx;
    }

    /* memmove handles overlapping source/destination ranges safely. */
    memmove(&fb->pixels[dst_idx], &fb->pixels[src_idx], (size_t)count * sizeof(uint16_t));
    mark_dirty_range(fb, dst_idx, count);
}

void dl165_fb_reset_dirty(dl165_fb_t *fb)
{
    fb->has_dirty = false;
    fb->dirty_x1 = 0;
    fb->dirty_y1 = 0;
    fb->dirty_x2 = 0;
    fb->dirty_y2 = 0;
}
