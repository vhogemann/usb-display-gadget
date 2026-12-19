/*
 * dl165_proto.h — DisplayLink DL-165 (`udl`) USB protocol decoder.
 *
 * This module implements the device-side (gadget) half of the protocol used by
 * the Linux kernel driver `drivers/gpu/drm/udl/`.
 *
 * There are two USB communication paths:
 *   1. Control Endpoint (EP0):
 *      - Vendor descriptor read (type 0x5F): reports max pixel limit
 *      - Standard channel select (bRequest 0x12): 16-byte handshake
 *      - EDID read (bRequest 0x02): host reads our 128-byte EDID one byte at a time
 *
 *   2. Bulk OUT Endpoint (EP1):
 *      - Continuous stream of commands starting with 0xAF:
 *          0xAF 0x20 <reg> <val>   Write display register (width, height, blanking, etc.)
 *          0xAF 0x68 ...           Raw 16-bit RGB565 pixel write
 *          0xAF 0x69 ...           Run-length encoded (RLE) 16-bit pixel write
 *          0xAF 0x6A ...           Framebuffer-to-framebuffer 16-bit pixel copy
 *          0xAF 0x6B ...           Combined raw + RLE 16-bit write (main Linux `udl` format!)
 *          0xAF (repeated / tail)  No-op padding bytes between/after commands
 *
 * Because USB bulk transfers (URBs) can split a command at ANY byte boundary,
 * the EP1 parser is written as a byte-by-byte finite state machine (`parse_state`)
 * so partial chunks never lose synchronization.
 */

#ifndef DL165_PROTO_H
#define DL165_PROTO_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

#include "edid.h"
#include "framebuffer.h"

/* USB Bulk command prefix and opcodes (matching Linux udl_proto.h). */
#define DL165_MSG_BULK        0xAFU
#define DL165_CMD_WRITEREG      0x20U
#define DL165_CMD_MISC40        0x40U
#define DL165_CMD_WRITERAW8     0x60U
#define DL165_CMD_WRITERL8      0x61U
#define DL165_CMD_WRITECOPY8    0x62U
#define DL165_CMD_WRITERLX8     0x63U
#define DL165_CMD_WRITERAW16    0x68U
#define DL165_CMD_WRITERL16     0x69U
#define DL165_CMD_WRITECOPY16   0x6AU
#define DL165_CMD_WRITERLX16    0x6BU
#define DL165_CMD_WRITECOMP8    0x70U
#define DL165_CMD_WRITECOMP16   0x78U
#define DL165_CMD_SYNC          0xA0U
#define DL165_CMD_HUFFMAN_TABLE 0xE0U

/* Key DisplayLink video registers (written via 0xAF 0x20 <reg> <val>). */
#define DL165_REG_COLORDEPTH     0x00U
#define DL165_REG_HPIXELS_HI     0x0FU
#define DL165_REG_HPIXELS_LO     0x10U
#define DL165_REG_VPIXELS_HI     0x17U
#define DL165_REG_VPIXELS_LO     0x18U
#define DL165_REG_BLANKMODE      0x1FU
#define DL165_REG_BASE16_ADDR2   0x20U
#define DL165_REG_BASE16_ADDR1   0x21U
#define DL165_REG_BASE16_ADDR0   0x22U
#define DL165_REG_STRIDE16_ADDR2 0x23U
#define DL165_REG_STRIDE16_ADDR1 0x24U
#define DL165_REG_STRIDE16_ADDR0 0x25U
#define DL165_REG_VIDREG_LOCK    0xFFU

/* EP0 USB control request codes used by Linux `udl` and Windows DisplayLink drivers. */
#define DL165_USB_REQ_EDID_READ       0x02U
#define DL165_USB_REQ_RAM_WRITE       0x03U
#define DL165_USB_REQ_RAM_READ        0x04U
#define DL165_USB_REQ_DESC_VERIFY     0x05U
#define DL165_USB_REQ_GET_STATUS      0x06U
#define DL165_USB_REQ_GET_DESCRIPTOR  0x06U
#define DL165_USB_REQ_SELECT_CHANNEL  0x12U
#define DL165_USB_REQ_UNKNOWN_14      0x14U
#define DL165_DESC_TYPE_VENDOR        0x5FU

/* RAM window backing 0xC000..0xCFFF (includes registers at 0xC300..0xC3FF). */
#define DL165_RAM_WINDOW_BASE         0xC000U
#define DL165_RAM_WINDOW_SIZE         0x1000U

/* Maximum Huffman decompression table entries (standard Windows table = 512). */
#define DL165_HUFF_MAX_ENTRIES        512U

/* Packed size of the 0x5F vendor firmware descriptor (with MaxArea/MaxWidth/MaxHeight). */
#define DL165_VENDOR_DESC_SIZE        26U

/* Full DisplayLink DL-1x5 16 MiB virtual video RAM space (supports double buffering). */
#define DL165_VRAM_SIZE               (16U * 1024U * 1024U)

/*
 * Internal parser states for the EP1 bulk byte stream.
 * Having explicit states makes the stream parser easy to read and completely
 * immune to USB packet splits occurring in the middle of a command.
 */
typedef enum {
    PARSE_WAIT_PREFIX = 0,  /* Waiting for 0xAF command start byte */
    PARSE_CMD_OPCODE,       /* Reading opcode byte right after 0xAF */

    /* 0xAF 0x20 <reg> <val> */
    PARSE_REG_ADDR,
    PARSE_REG_VAL,

    /* Shared header for pixel commands: 3-byte address + 1-byte pixel count */
    PARSE_PIX_ADDR2,
    PARSE_PIX_ADDR1,
    PARSE_PIX_ADDR0,
    PARSE_PIX_TOTAL_COUNT,

    /* 0x68 WRITERAW16: read `pixels_left` raw big-endian 16-bit pixels */
    PARSE_RAW16_HI,
    PARSE_RAW16_LO,

    /* 0x69 WRITERL16: alternating <repeat_count> <hi> <lo> */
    PARSE_RL16_COUNT,
    PARSE_RL16_HI,
    PARSE_RL16_LO,

    /* 0x6A WRITECOPY16: 3-byte source address after header */
    PARSE_COPY16_SRC2,
    PARSE_COPY16_SRC1,
    PARSE_COPY16_SRC0,

    /*
     * 0x6B WRITERLX16 (Linux `udl` primary pixel format!):
     *   Header gives `total_pixels` (0 means 256).
     *   Then alternating:
     *     1. `raw_count` (0 means 256) followed by `raw_count` raw BE16 pixels
     *     2. If pixels still remain: `repeat_count` (0 means 256) repeating
     *        the LAST raw pixel `repeat_count` additional times!
     */
    PARSE_RLX16_RAW_COUNT,
    PARSE_RLX16_RAW_HI,
    PARSE_RLX16_RAW_LO,
    PARSE_RLX16_REPEAT_COUNT,

    /* 0x60..0x63: 8-bit plane commands (consumed cleanly to keep stream in sync) */
    PARSE_RAW8_DATA,
    PARSE_RL8_COUNT,
    PARSE_RL8_VAL,
    PARSE_COPY8_SRC2,
    PARSE_COPY8_SRC1,
    PARSE_COPY8_SRC0,
    PARSE_RLX8_RAW_COUNT,
    PARSE_RLX8_RAW_VAL,
    PARSE_RLX8_REPEAT_COUNT,

    /* 0x70 / 0x78: Huffman bit-stream compressed pixel writes */
    PARSE_COMP8_BITS,
    PARSE_COMP16_BITS,

    /* 0xAF 0xE0 <magic:BE32> <pad:BE16> <entry_count:BE16> <entry_count * 9 bytes> */
    PARSE_HUFF_HEADER,
    PARSE_HUFF_ENTRIES,
    PARSE_SKIP_BYTES
} dl165_parse_state_t;

/* Single branch (bit 0 or bit 1) of a DisplayLink Huffman decompression entry. */
typedef struct {
    uint16_t color;
    uint16_t jump;
} dl165_huff_branch_t;

/* Full state of an emulated DisplayLink DL-165 device. */
typedef struct {
    dl165_fb_t *fb;                        /* Target RGB565 framebuffer */
    uint8_t     edid[DL165_EDID_SIZE];     /* 128-byte monitor EDID */
    uint32_t    sku_pixel_limit;           /* Max pixels advertised in vendor desc */
    bool        channel_selected;          /* True after EP0 0x12 handshake */

    /* Shadow copy of all 256 DisplayLink registers (0x00..0xFF). */
    uint8_t     regs[256];
    /* 4 KiB RAM window covering 0xC000..0xCFFF (0xC300..0xC3FF mirrors regs). */
    uint8_t     ram_window[DL165_RAM_WINDOW_SIZE];
    uint32_t    base16_addr;               /* 24-bit base offset of 16bpp framebuffer */
    uint32_t    stride16_bytes;            /* 24-bit line stride of 16bpp framebuffer */
    uint32_t    last_flipped_base16;       /* Last base16_addr flushed from VRAM -> fb */
    uint8_t    *vram;                      /* 16 MiB virtual VRAM (LE RGB565 bytes) */

    /* Huffman decompression table loaded by `0xAF 0xE0` (used by 0x70 / 0x78). */
    dl165_huff_branch_t huff_table[DL165_HUFF_MAX_ENTRIES][2];
    uint16_t            huff_entry_count;
    uint16_t            huff_cur_entry;
    uint8_t             huff_entry_buf[9];
    uint8_t             huff_entry_pos;
    uint16_t            comp_table_idx;
    uint16_t            comp_accum;

    /* Bulk stream parser state machine fields. */
    dl165_parse_state_t state;
    uint8_t             cur_opcode;
    uint8_t             cur_reg;
    uint32_t            cur_addr;          /* Current destination byte address */
    uint32_t            src_addr;          /* Source address for COPY16 */
    uint32_t            pixels_left;       /* Remaining pixels in current command */
    uint32_t            span_left;         /* Remaining raw pixels in current RLX16 span */
    uint32_t            rl_count;          /* Repeat count for RL16 */
    uint8_t             pixel_hi;          /* High byte of big-endian RGB565 pixel */
    uint16_t            last_pixel;        /* Last written pixel (repeated by RLX16) */
    uint32_t            skip_bytes_left;   /* Remaining payload bytes to skip cleanly */
    uint8_t             huff_hdr[8];       /* 8-byte header for 0xAF 0xE0 table upload */
    uint8_t             huff_hdr_pos;

    /* Diagnostic counters (helpful for logging & debugging). */
    uint64_t            total_bulk_bytes;
    uint64_t            total_commands;
    uint64_t            total_pixels_written;
    uint64_t            unknown_opcodes;
} dl165_proto_t;

/*
 * Initialize the protocol state machine and generate an EDID advertising
 * `pref_width x pref_height @ pref_hz` as the preferred display mode.
 */
void dl165_proto_init(dl165_proto_t *proto, dl165_fb_t *fb,
                      uint16_t pref_width, uint16_t pref_height, uint8_t pref_hz);

/* Release resources owned by `proto` (the 16 MiB virtual VRAM shadow). */
void dl165_proto_destroy(dl165_proto_t *proto);

/*
 * Handle a USB EP0 control request from the host.
 *
 * For IN requests (host reading from us, e.g., EDID or vendor descriptor):
 *   Writes response bytes into `out_buf` (up to `out_cap`) and returns the
 *   number of bytes to send back (>= 0), or -1 if the request is unsupported
 *   (caller should stall EP0).
 *
 * For OUT requests (host writing to us, e.g., channel select 0x12):
 *   Returns 0 if accepted (caller should read `wLength` bytes from EP0), or -1
 *   if unsupported.
 */
int dl165_proto_handle_ep0(dl165_proto_t *proto,
                           uint8_t bmRequestType,
                           uint8_t bRequest,
                           uint16_t wValue,
                           uint16_t wIndex,
                           uint16_t wLength,
                           uint8_t *out_buf,
                           size_t out_cap);

/*
 * Process the payload bytes received from an accepted EP0 OUT control request
 * (e.g. `0x40 0x03` RAM writes targeting the register window at `0xC300..0xC3FF`).
 */
void dl165_proto_handle_ep0_out_data(dl165_proto_t *proto,
                                     uint8_t bRequest,
                                     uint16_t wValue,
                                     uint16_t wIndex,
                                     const uint8_t *data,
                                     size_t len);

/*
 * Feed a chunk of raw bytes received on Bulk EP1 OUT into the parser.
 * Updates `proto->fb` (and its dirty rectangle) in place.
 */
void dl165_proto_feed_bulk(dl165_proto_t *proto, const uint8_t *data, size_t len);

#endif /* DL165_PROTO_H */
