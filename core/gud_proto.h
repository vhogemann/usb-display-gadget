/*
 * gud_proto.h — Device-side Generic USB Display (GUD, 1d50:614d) protocol core.
 *
 * Implements the exact wire layout of mainline Linux 5.13+ `include/drm/gud.h`
 * using portable C11 and explicit little-endian packing (no kernel header
 * dependency, so host GCC and Android NDK API 26 both compile cleanly).
 *
 * Unlike DisplayLink DL-165 (`udl`):
 *   - Every EP0 control request uses standard `USB_RECIP_INTERFACE` (0x01),
 *     so modern Android kernels (4.14+) need ZERO kernel patches.
 *   - Linux `drm_gud` discovers the Bulk OUT endpoint dynamically (works on
 *     both `dummy_hcd` EP 2 OUT and real hardware EP 1 OUT).
 *   - Pixel transfers are native LITTLE-ENDIAN RGB565 with optional raw LZ4
 *     block compression (`GUD_COMPRESSION_LZ4`).
 */

#ifndef USBDISP_GUD_PROTO_H
#define USBDISP_GUD_PROTO_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "edid.h"
#include "framebuffer.h"

/* Display descriptor magic & protocol version (include/drm/gud.h). */
#define GUD_DISPLAY_MAGIC               0x1d50614dU
#define GUD_PROTOCOL_VERSION            1U

/* Display descriptor flags. */
#define GUD_DISPLAY_FLAG_STATUS_ON_SET  0x01U
#define GUD_DISPLAY_FLAG_FULL_UPDATE    0x02U

/* Compression bitmask. */
#define GUD_COMPRESSION_LZ4             0x01U

/* Supported framebuffer bounds (covers landscape & portrait up to 2048x2048). */
#define GUD_MAX_BUFFER_SIZE             (4U * 1024U * 1024U)
#define GUD_MIN_WIDTH                   320U
#define GUD_MAX_WIDTH                   DL165_MAX_WIDTH
#define GUD_MIN_HEIGHT                  200U
#define GUD_MAX_HEIGHT                  DL165_MAX_HEIGHT

/* USB EP0 Vendor Interface Control Request codes (bmRequestType = 0xC1 / 0x41). */
#define GUD_REQ_GET_STATUS                  0x00U
#define GUD_REQ_GET_DESCRIPTOR              0x01U
#define GUD_REQ_GET_FORMATS                 0x40U
#define GUD_REQ_GET_PROPERTIES              0x41U
#define GUD_REQ_GET_CONNECTORS              0x50U
#define GUD_REQ_GET_CONNECTOR_PROPERTIES    0x51U
#define GUD_REQ_SET_CONNECTOR_FORCE_DETECT  0x53U
#define GUD_REQ_GET_CONNECTOR_STATUS        0x54U
#define GUD_REQ_GET_CONNECTOR_MODES         0x55U
#define GUD_REQ_GET_CONNECTOR_EDID          0x56U
#define GUD_REQ_SET_BUFFER                  0x60U
#define GUD_REQ_SET_STATE_CHECK             0x61U
#define GUD_REQ_SET_STATE_COMMIT            0x62U
#define GUD_REQ_SET_CONTROLLER_ENABLE       0x63U
#define GUD_REQ_SET_DISPLAY_ENABLE          0x64U

/* GUD status codes returned by GUD_REQ_GET_STATUS. */
#define GUD_STATUS_OK                       0x00U
#define GUD_STATUS_BUSY                     0x01U
#define GUD_STATUS_REQUEST_NOT_SUPPORTED    0x02U
#define GUD_STATUS_PROTOCOL_ERROR           0x03U
#define GUD_STATUS_INVALID_PARAMETER        0x04U
#define GUD_STATUS_ERROR                    0x05U

/* Pixel formats. */
#define GUD_PIXEL_FORMAT_RGB565             0x40U

/* Connector types and status. */
#define GUD_CONNECTOR_TYPE_PANEL            0x00U
#define GUD_CONNECTOR_STATUS_DISCONNECTED   0x00U
#define GUD_CONNECTOR_STATUS_CONNECTED      0x01U

/* Display mode flags (matching DRM / RandR + GUD internal flags). */
#define GUD_DISPLAY_MODE_FLAG_PHSYNC        (1U << 0)
#define GUD_DISPLAY_MODE_FLAG_NVSYNC        (1U << 3)
#define GUD_DISPLAY_MODE_FLAG_PREFERRED     (1U << 10)

/* Exact packed wire sizes matching `include/drm/gud.h`. */
#define GUD_DESCRIPTOR_SIZE                 30U
#define GUD_CONNECTOR_DESC_SIZE             5U
#define GUD_DISPLAY_MODE_SIZE               24U
#define GUD_SET_BUFFER_SIZE                 25U
#define GUD_STATE_BASE_SIZE                 26U
#define GUD_PROPERTY_SIZE                   10U

/* Events returned by `gud_proto_handle_ep0_out()`. */
typedef enum {
    GUD_EVT_ERROR         = -1,
    GUD_EVT_NONE          =  0,
    GUD_EVT_BUFFER_ARMED  =  1, /* SET_BUFFER accepted; bulk transfer expected next */
    GUD_EVT_MODE_CHANGED  =  2, /* SET_STATE_COMMIT resized the framebuffer */
    GUD_EVT_BLANK_CHANGED =  3, /* CONTROLLER/DISPLAY_ENABLE changed blank state */
} gud_evt_t;

/* Parsed `GUD_REQ_SET_BUFFER` transfer description. */
typedef struct {
    uint32_t x;
    uint32_t y;
    uint32_t width;
    uint32_t height;
    uint32_t length;            /* Uncompressed byte size (width * height * 2) */
    uint32_t compressed_length; /* Compressed size when compression == LZ4 */
    uint32_t wire_length;       /* Exact byte count arriving on Bulk OUT */
    uint8_t  compression;       /* 0 = raw, GUD_COMPRESSION_LZ4 = raw LZ4 block */
} gud_buffer_req_t;

/* Full state of an emulated GUD display device. */
typedef struct {
    dl165_fb_t      *fb;
    uint8_t          edid[DL165_EDID_SIZE];
    uint16_t         pref_width;
    uint16_t         pref_height;
    uint8_t          pref_hz;

    uint8_t          last_status;
    uint16_t         pending_width;
    uint16_t         pending_height;
    bool             has_pending_state;
    bool             controller_enabled;
    bool             display_enabled;

    gud_buffer_req_t pending_buf;
    bool             has_pending_buf;

    /* Diagnostic counters. */
    uint64_t         total_bulk_bytes;
    uint64_t         total_rects;
    uint64_t         total_lz4_rects;
    uint64_t         total_ep0_reqs;
} gud_proto_t;

/* Initialize GUD state machine and generate a matching 128-byte EDID. */
void gud_proto_init(gud_proto_t *proto, dl165_fb_t *fb,
                    uint16_t pref_width, uint16_t pref_height, uint8_t pref_hz);

/*
 * Handle a USB EP0 IN vendor-interface request.
 * Returns number of bytes written to `out_buf` (>= 0, may be 0 for valid ZLP),
 * or -1 if the request should be stalled.
 */
int gud_proto_handle_ep0_in(gud_proto_t *proto,
                            uint8_t bmRequestType,
                            uint8_t bRequest,
                            uint16_t wValue,
                            uint16_t wIndex,
                            uint16_t wLength,
                            uint8_t *out_buf,
                            size_t out_cap);

/*
 * Handle a USB EP0 OUT vendor-interface request and its payload (`data[0..len)`).
 * Returns a `gud_evt_t` value (`GUD_EVT_ERROR` = -1 to stall EP0).
 */
int gud_proto_handle_ep0_out(gud_proto_t *proto,
                             uint8_t bmRequestType,
                             uint8_t bRequest,
                             uint16_t wValue,
                             uint16_t wIndex,
                             const uint8_t *data,
                             size_t len);

/*
 * Apply a single GUD RGB565 dirty rectangle (raw or raw LZ4 block) into `fb`.
 * `scratch` (capacity `scratch_cap`) is required when `is_lz4` is true.
 * Updates `fb`'s dirty rectangle bounds automatically.
 * Returns 0 on success, -1 on bounds/decompression error.
 */
int gud_proto_apply_rect(dl165_fb_t *fb,
                         uint32_t x, uint32_t y,
                         uint32_t width, uint32_t height,
                         bool is_lz4,
                         const uint8_t *payload, size_t payload_len,
                         uint8_t *scratch, size_t scratch_cap);

#endif /* USBDISP_GUD_PROTO_H */
