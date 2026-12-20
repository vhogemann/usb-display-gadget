/*
 * lz4_block.h — Self-contained raw LZ4 block decompressor.
 *
 * Linux's GUD (Generic USB Display) driver (`drivers/gpu/drm/gud/`) compresses
 * dirty framebuffer rectangles using `LZ4_compress_default()`, which produces
 * a pure raw LZ4 block with NO frame header, magic number, or checksum.
 *
 * Having a small, zero-dependency, strictly bounds-checked C11 decompressor
 * keeps both the host daemon and Android NDK receiver free of external `liblz4`
 * packaging requirements.
 */

#ifndef USBDISP_LZ4_BLOCK_H
#define USBDISP_LZ4_BLOCK_H

#include <stddef.h>
#include <stdint.h>

/*
 * Decompress a raw LZ4 block from `src[0..src_len)` into `dst[0..dst_cap)`.
 *
 * Returns:
 *   - Exact number of decompressed bytes written (>= 0) on success.
 *   - -1 on invalid arguments, truncated input, invalid match offset
 *     (offset == 0 or offset > bytes written so far), integer overflow,
 *     or output buffer overflow (`dst_cap > INT_MAX` is also rejected).
 */
int lz4_block_decompress(const uint8_t *src, size_t src_len,
                         uint8_t *dst, size_t dst_cap);

#endif /* USBDISP_LZ4_BLOCK_H */
