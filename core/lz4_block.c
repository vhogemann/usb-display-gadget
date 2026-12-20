/*
 * lz4_block.c — Bounds-checked raw LZ4 block decompressor.
 *
 * Raw LZ4 block wire format (https://github.com/lz4/lz4/blob/dev/doc/lz4_Block_format.md):
 *   Repeated sequences until `src` is exhausted:
 *     1. token byte:
 *          high nibble (bits 7..4): literal length (0..14, or 15 => add extra bytes)
 *          low  nibble (bits 3..0): match length - 4 (0..14, or 15 => add extra bytes)
 *     2. Optional extra literal length bytes (keep adding while byte == 0xFF).
 *     3. Raw literal bytes (`lit_len` bytes).
 *        (If this reaches the end of `src`, the block terminates here.)
 *     4. 16-bit little-endian match offset (`1..dst_written`).
 *     5. Optional extra match length bytes (keep adding while byte == 0xFF).
 *     6. Copy `match_len` bytes from `dst - offset` to `dst`.
 *        When `offset < match_len`, the copy overlaps (used by LZ4 for RLE runs,
 *        such as repeating a 2-byte RGB565 pixel with `offset == 2`), so it MUST
 *        copy byte-by-byte rather than using `memcpy`.
 */

#include "lz4_block.h"

#include <limits.h>
#include <string.h>

/*
 * Read an LZ4 variable-length extension integer (used when a token nibble is 15).
 * Each byte contributes 0..255; bytes equal to 255 mean another byte follows.
 * Returns 0 on success, -1 on truncation or size_t overflow.
 */
static int read_extra_length(const uint8_t **src_ptr,
                             const uint8_t *src_end,
                             size_t *len_io)
{
    const uint8_t *src = *src_ptr;
    size_t len = *len_io;

    for (;;) {
        if (src >= src_end) {
            return -1;
        }
        uint8_t extra = *src++;
        if (len > SIZE_MAX - (size_t)extra) {
            return -1;
        }
        len += (size_t)extra;
        if (extra != 255U) {
            break;
        }
    }

    *src_ptr = src;
    *len_io = len;
    return 0;
}

int lz4_block_decompress(const uint8_t *src, size_t src_len,
                         uint8_t *dst, size_t dst_cap)
{
    if (dst_cap > (size_t)INT_MAX) {
        return -1;
    }
    if (src_len == 0U) {
        if (!dst && dst_cap > 0U) {
            return -1;
        }
        return 0;
    }
    if (!src || !dst) {
        return -1;
    }

    const uint8_t *const src_end = src + src_len;
    uint8_t *const dst_start = dst;
    uint8_t *const dst_end = dst + dst_cap;

    while (src < src_end) {
        /* 1. Read sequence token byte. */
        uint8_t token = *src++;

        /* 2. Decode literal length (high nibble + optional extension bytes). */
        size_t lit_len = (size_t)(token >> 4);
        if (lit_len == 15U) {
            if (read_extra_length(&src, src_end, &lit_len) != 0) {
                return -1;
            }
        }

        /* 3. Copy raw literals with strict input and output bounds checks. */
        if (lit_len > (size_t)(src_end - src) ||
            lit_len > (size_t)(dst_end - dst)) {
            return -1;
        }
        if (lit_len > 0U) {
            memcpy(dst, src, lit_len);
            src += lit_len;
            dst += lit_len;
        }

        /* Valid LZ4 blocks always end after the final literals section. */
        if (src == src_end) {
            break;
        }

        /* 4. Read 16-bit little-endian back-reference offset. */
        if ((size_t)(src_end - src) < 2U) {
            return -1;
        }
        uint16_t offset = (uint16_t)((uint16_t)src[0] | ((uint16_t)src[1] << 8));
        src += 2;

        if (offset == 0U || (size_t)offset > (size_t)(dst - dst_start)) {
            return -1;
        }

        /* 5. Decode match length (low nibble + 4 + optional extension bytes). */
        size_t match_nibble = (size_t)(token & 0x0FU);
        size_t match_len = match_nibble + 4U;
        if (match_nibble == 15U) {
            if (read_extra_length(&src, src_end, &match_len) != 0) {
                return -1;
            }
        }

        /* 6. Copy match bytes (fast paths for common RGB565 RLE offsets). */
        if (match_len > (size_t)(dst_end - dst)) {
            return -1;
        }
        const uint8_t *match_src = dst - (size_t)offset;
        if ((size_t)offset >= match_len) {
            memcpy(dst, match_src, match_len);
        } else if (offset == 1U) {
            memset(dst, match_src[0], match_len);
        } else if (offset == 2U) {
            /* Repeat 2-byte RGB565 pixel using 64-bit-friendly pattern stores. */
            const uint8_t pat8[8] = {
                match_src[0], match_src[1], match_src[0], match_src[1],
                match_src[0], match_src[1], match_src[0], match_src[1],
            };
            size_t i = 0U;
            while (i + 8U <= match_len) {
                memcpy(dst + i, pat8, 8U);
                i += 8U;
            }
            for (; i < match_len; i++) {
                dst[i] = pat8[i & 1U];
            }
        } else if (offset == 4U) {
            const uint8_t pat8[8] = {
                match_src[0], match_src[1], match_src[2], match_src[3],
                match_src[0], match_src[1], match_src[2], match_src[3],
            };
            size_t i = 0U;
            while (i + 8U <= match_len) {
                memcpy(dst + i, pat8, 8U);
                i += 8U;
            }
            for (; i < match_len; i++) {
                dst[i] = pat8[i & 3U];
            }
        } else {
            for (size_t i = 0U; i < match_len; i++) {
                dst[i] = match_src[i];
            }
        }
        dst += match_len;
    }

    return (int)(dst - dst_start);
}
