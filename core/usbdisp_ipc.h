/*
 * usbdisp_ipc.h — Compact framed IPC protocol for GUD streams on TCP :5565.
 *
 * In DisplayLink DL-165 mode, `dl165d` forwards the raw `0xAF` byte stream
 * directly to the Android app. In GUD mode, rectangle bounds, compression
 * flags, modesets, and blanking arrive as USB EP0 control requests rather than
 * inline bulk commands, so `dl165d` frames them with this fixed 28-byte
 * little-endian header:
 *
 *   Offset  Size  Field
 *   ------  ----  ----------------------------------------------------------
 *     0       4   magic       (0x31445547U -> ASCII bytes 'G','U','D','1')
 *     4       2   type        (MODE=1, RECT=2, BLANK=3)
 *     6       2   flags       (RECT: FLAG_LZ4=1; BLANK: FLAG_BLANKED=1)
 *     8       4   x           (dirty rectangle left edge in pixels)
 *    12       4   y           (dirty rectangle top edge in pixels)
 *    16       4   width       (mode or rectangle width in pixels)
 *    20       4   height      (mode or rectangle height in pixels)
 *    24       4   payload_len (bytes immediately following this header)
 *
 * On connect, `jni_bridge.c` reads the first 4 bytes to auto-detect `"GUD1"`
 * (framed GUD mode) vs raw `0xAF` (legacy DisplayLink DL-165 mode).
 */

#ifndef USBDISP_IPC_H
#define USBDISP_IPC_H

#include <stdint.h>

#define USBDISP_IPC_MAGIC        0x31445547U /* Little-endian bytes "GUD1" */
#define USBDISP_IPC_HEADER_SIZE  28U

/* Packet types. */
#define USBDISP_IPC_MODE         1U
#define USBDISP_IPC_RECT         2U
#define USBDISP_IPC_BLANK        3U

/* Packet flags (per packet type). */
#define USBDISP_IPC_FLAG_LZ4     0x0001U /* RECT payload is raw LZ4 block */
#define USBDISP_IPC_FLAG_BLANKED 0x0001U /* BLANK: 1 = blanked/off, 0 = on */

typedef struct {
    uint32_t magic;
    uint16_t type;
    uint16_t flags;
    uint32_t x;
    uint32_t y;
    uint32_t width;
    uint32_t height;
    uint32_t payload_len;
} usbdisp_ipc_header_t;

static inline void usbdisp_ipc_write_le16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xFFU);
    p[1] = (uint8_t)((v >> 8) & 0xFFU);
}

static inline void usbdisp_ipc_write_le32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFFU);
    p[1] = (uint8_t)((v >> 8) & 0xFFU);
    p[2] = (uint8_t)((v >> 16) & 0xFFU);
    p[3] = (uint8_t)((v >> 24) & 0xFFU);
}

static inline uint16_t usbdisp_ipc_read_le16(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static inline uint32_t usbdisp_ipc_read_le32(const uint8_t *p)
{
    return ((uint32_t)p[0]) |
           ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

/* Serialize `hdr` into 28 explicit little-endian wire bytes. */
static inline void usbdisp_ipc_pack(const usbdisp_ipc_header_t *hdr,
                                    uint8_t out[USBDISP_IPC_HEADER_SIZE])
{
    usbdisp_ipc_write_le32(&out[0],  hdr->magic);
    usbdisp_ipc_write_le16(&out[4],  hdr->type);
    usbdisp_ipc_write_le16(&out[6],  hdr->flags);
    usbdisp_ipc_write_le32(&out[8],  hdr->x);
    usbdisp_ipc_write_le32(&out[12], hdr->y);
    usbdisp_ipc_write_le32(&out[16], hdr->width);
    usbdisp_ipc_write_le32(&out[20], hdr->height);
    usbdisp_ipc_write_le32(&out[24], hdr->payload_len);
}

/* Parse 28 little-endian wire bytes into `hdr`. Returns 0 if magic matches, -1 otherwise. */
static inline int usbdisp_ipc_unpack(const uint8_t in[USBDISP_IPC_HEADER_SIZE],
                                     usbdisp_ipc_header_t *hdr)
{
    uint32_t magic = usbdisp_ipc_read_le32(&in[0]);
    if (magic != USBDISP_IPC_MAGIC) {
        return -1;
    }
    hdr->magic       = magic;
    hdr->type        = usbdisp_ipc_read_le16(&in[4]);
    hdr->flags       = usbdisp_ipc_read_le16(&in[6]);
    hdr->x           = usbdisp_ipc_read_le32(&in[8]);
    hdr->y           = usbdisp_ipc_read_le32(&in[12]);
    hdr->width       = usbdisp_ipc_read_le32(&in[16]);
    hdr->height      = usbdisp_ipc_read_le32(&in[20]);
    hdr->payload_len = usbdisp_ipc_read_le32(&in[24]);
    return 0;
}

#endif /* USBDISP_IPC_H */
