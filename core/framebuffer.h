/*
 * framebuffer.h — Shared RGB565 framebuffer with dirty-rectangle tracking.
 *
 * The DisplayLink protocol writes pixels into a linear 16-bit RGB565 video
 * RAM array (2 bytes per pixel). This module holds that video memory and
 * tracks which rectangular area changed ("dirty rect") so our renderer
 * (SDL2 on Fedora or OpenGL ES on Android) only redraws when needed.
 */

#ifndef DL165_FRAMEBUFFER_H
#define DL165_FRAMEBUFFER_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

/*
 * Maximum supported resolution (2048x2048 @ 2 bytes/pixel = 8.0 MiB).
 * Easily covers both landscape (1280x800, 1920x1200) and portrait (800x1280,
 * 1200x1920) modes on the Fire HD 10.
 */
#define DL165_MAX_WIDTH   2048U
#define DL165_MAX_HEIGHT  2048U
#define DL165_MAX_FB_BYTES (DL165_MAX_WIDTH * DL165_MAX_HEIGHT * 2U)

/* POSIX shared memory name used between `dl165d` and `dl165-preview`. */
#define DL165_SHM_NAME "/dl165_fb"
#define DL165_SHM_MAGIC 0x444C3136U /* ASCII "DL16" */

/*
 * Header placed at the very start of the shared memory region so any viewer
 * process (`dl165-preview` or future Android bridge) can read the current
 * resolution, blanking state, frame counter, and pixels with zero copies.
 */
typedef struct {
    uint32_t magic;          /* Must equal DL165_SHM_MAGIC */
    uint32_t width;          /* Active display width in pixels */
    uint32_t height;         /* Active display height in pixels */
    uint32_t blanked;        /* 0 = visible, non-zero = display blanked/off */
    uint64_t frame_seq;      /* Incremented whenever pixels or mode change */
    uint32_t dirty_x1;       /* Bounding box of modified pixels (inclusive) */
    uint32_t dirty_y1;
    uint32_t dirty_x2;       /* Exclusive right/bottom edges */
    uint32_t dirty_y2;
    uint8_t  pixels[DL165_MAX_FB_BYTES]; /* Linear LE RGB565 pixel buffer */
} dl165_shm_t;

/*
 * Local wrapper around a pixel buffer (either heap-allocated for unit tests
 * or backed by `dl165_shm_t` for live rendering).
 */
typedef struct {
    uint16_t *pixels;        /* Pointer to RGB565 pixels (little-endian) */
    size_t    pixel_cap;     /* Maximum number of uint16_t pixels in `pixels` */
    uint32_t  width;         /* Current active width */
    uint32_t  height;        /* Current active height */
    bool      blanked;       /* True when host turned display output off */

    /* Dirty rectangle tracking since last flush. */
    bool      has_dirty;
    uint32_t  dirty_x1;
    uint32_t  dirty_y1;
    uint32_t  dirty_x2;
    uint32_t  dirty_y2;
} dl165_fb_t;

/* Initialize `fb` to wrap an existing pixel buffer of `pixel_cap` uint16_t slots. */
void dl165_fb_init(dl165_fb_t *fb, uint16_t *pixel_storage, size_t pixel_cap,
                   uint32_t initial_width, uint32_t initial_height);

/* Change the active display dimensions and clear the screen to black. */
void dl165_fb_resize(dl165_fb_t *fb, uint32_t width, uint32_t height);

/*
 * Write a single RGB565 pixel at linear 16bpp byte offset `byte_addr`.
 * Updates the dirty bounding box automatically; safely ignores out-of-bounds.
 */
void dl165_fb_put_pixel_at_byte_addr(dl165_fb_t *fb, uint32_t byte_addr, uint16_t rgb565);

/*
 * Repeat `rgb565` `count` times starting at `byte_addr` (2 bytes per pixel).
 * Used for RLE runs (`0x69` and `0x6B`).
 */
void dl165_fb_fill_at_byte_addr(dl165_fb_t *fb, uint32_t byte_addr,
                                uint16_t rgb565, uint32_t count);

/*
 * Copy `count` pixels within the framebuffer from `src_byte_addr` to
 * `dst_byte_addr` (used by `0xAF 0x6A` WRITECOPY16).
 */
void dl165_fb_copy_pixels(dl165_fb_t *fb, uint32_t dst_byte_addr,
                          uint32_t src_byte_addr, uint32_t count);

/* Clear the dirty rectangle after a viewer has consumed it. */
void dl165_fb_reset_dirty(dl165_fb_t *fb);

#endif /* DL165_FRAMEBUFFER_H */
