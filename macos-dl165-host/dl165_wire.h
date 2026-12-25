/*
 * dl165_wire.h — Pure ISO C11 DisplayLink DL-1x5 wire encoder & EDID parser.
 *
 * This module implements the host-side half of the DisplayLink DL-120/125/
 * 160/165/195 (`udl`) USB bulk protocol with zero platform dependencies:
 *   - VESA EDID 1.3 Detailed Timing Descriptor #1 + monitor name parsing
 *   - Exact DL-1x5 LFSR16 timing register encoding (matching Linux udl)
 *   - Stateful BGRA8888 -> RGB565 diffing with gap coalescing
 *   - Combined raw + RLE 16-bit (`0xAF 0x6B` WRITERLX16) packetization
 */

#ifndef DL165_WIRE_H
#define DL165_WIRE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/*
 * Maximum USB Bulk OUT transfer size emitted per chunk.
 * 32 KiB is optimal for USB 2.0 High-Speed and stays safely under the
 * Fire HD 10 MT8173 MU3D 16-bit QMU DMA descriptor limit (65535 bytes).
 */
#define DL165_WIRE_CHUNK_SIZE        32768U
#define DL165_WIRE_MAX_MODESET_BYTES 256U
#define DL165_WIRE_MAX_BLANK_BYTES   32U

/* Display timing & identity extracted from a 128-byte VESA EDID block. */
typedef struct {
    uint16_t width;
    uint16_t height;
    uint8_t  refresh_hz;
    uint32_t clock_khz;
    uint16_t htotal;
    uint16_t hsync_start;
    uint16_t hsync_end;
    uint16_t vtotal;
    uint16_t vsync_start;
    uint16_t vsync_end;
    uint16_t width_mm;
    uint16_t height_mm;
    char     monitor_name[14]; /* Up to 13 ASCII chars + NUL */
} dl165_mode_t;

/* Screen-space rectangle in pixel coordinates. */
typedef struct {
    uint32_t x;
    uint32_t y;
    uint32_t w;
    uint32_t h;
} dl165_rect_t;

/* Callback invoked with each encoded bulk USB chunk (len <= DL165_WIRE_CHUNK_SIZE). */
typedef int (*dl165_chunk_cb_t)(const uint8_t *data, size_t len, void *ctx);

/* Stateful frame diffing and WRITERLX16 packet encoder. */
typedef struct {
    uint32_t  width;
    uint32_t  height;
    uint16_t *shadow;     /* Last transmitted LE RGB565 frame (width * height) */
    uint8_t  *buf;        /* Output staging buffer (buf_cap bytes) */
    size_t    buf_cap;
    size_t    buf_len;
    bool      force_full; /* When true, encode every pixel on the next frame */
} dl165_encoder_t;

/*
 * DisplayLink DL-1x5 16-bit LFSR timing counter encoder.
 * Matches Linux `drivers/gpu/drm/udl/udl_modeset.c` (taps: 15, 4, 2, 1).
 */
uint16_t dl165_lfsr16(uint16_t actual_count);

/*
 * Parse the preferred mode (DTD #1), physical dimensions, and monitor name
 * from a 128-byte VESA EDID 1.3 block.
 * Returns 0 on success, or -1 if the header, checksum, or timings are invalid.
 */
int dl165_edid_parse_mode(const uint8_t edid[128], dl165_mode_t *out);

/*
 * Populate `out` with CVT-RB fallback timings matching `core/edid.c`.
 */
void dl165_mode_make_fallback(uint16_t width, uint16_t height,
                              uint8_t refresh_hz, dl165_mode_t *out);

/*
 * Build the complete DL-1x5 mode-setting register sequence, unblank, lock,
 * dummy 1-pixel WRITECOPY16 (to start scanout on real ASICs), and trailing 0xAF.
 * Returns bytes written, or 0 if `mode` is NULL or `cap` is too small.
 */
size_t dl165_wire_build_modeset(const dl165_mode_t *mode,
                                uint8_t *out, size_t cap);

/*
 * Build the DL-1x5 blank/unblank register sequence (0xFF=0, 0x1F=0/1, 0xFF=0xFF, 0xAF).
 * Returns bytes written, or 0 if `cap` is too small.
 */
size_t dl165_wire_build_blank(bool blank, uint8_t *out, size_t cap);

/*
 * Initialize the stateful encoder for a `width x height` frame.
 * Returns 0 on success, or -1 on invalid dimensions or allocation failure.
 */
int dl165_encoder_init(dl165_encoder_t *enc, uint32_t width, uint32_t height);

/* Free buffers owned by `enc` and zero the struct. */
void dl165_encoder_destroy(dl165_encoder_t *enc);

/* Mark the entire framebuffer dirty so the next encode retransmits all pixels. */
void dl165_encoder_invalidate(dl165_encoder_t *enc);

/*
 * Encode changed pixels from a BGRA8888 frame (row stride `bgra_stride` bytes).
 * If `rects` is NULL or `rect_count == 0` (or `enc->force_full` is true), the
 * full frame is scanned. Otherwise only the supplied dirty rects are scanned.
 *
 * Unchanged frames invoke `emit_cb` zero times and set `*out_bytes_sent = 0`.
 * Returns 0 on success, or -1 on invalid arguments or callback failure.
 */
int dl165_encoder_encode_bgra(dl165_encoder_t *enc,
                              const uint8_t *bgra,
                              size_t bgra_stride,
                              const dl165_rect_t *rects,
                              size_t rect_count,
                              dl165_chunk_cb_t emit_cb,
                              void *cb_ctx,
                              size_t *out_bytes_sent);

#endif /* DL165_WIRE_H */
