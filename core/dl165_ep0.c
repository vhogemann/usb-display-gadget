/*
 * dl165_ep0.c — DisplayLink DL-165 USB EP0 control request handlers.
 *
 * Implements the complete EP0 control surface expected by both Linux `udl.ko`
 * and Windows 11 DisplayLink (`11.5+`):
 *   - 0x5F vendor firmware descriptor (MaxArea/MaxWidth/MaxHeight TLVs)
 *   - 0x05 vendor descriptor CRC verification (polynomial 0x101E)
 *   - 0x06 device status & capabilities word
 *   - 0x02 single-byte (`0x00A1`) and multi-byte (`0x10A1`) EDID reads
 *   - 0x03 / 0x04 4 KiB RAM window (`0xC000..0xCFFF`, mirroring regs at `0xC300`)
 *   - 0x12 channel select & 0x14 auxiliary vendor OUT handshake
 */

#include "dl165_internal.h"

#include <string.h>

static inline void put_le32_bytes(uint8_t out[4], uint32_t v)
{
    out[0] = (uint8_t)((v >>  0) & 0xFFU);
    out[1] = (uint8_t)((v >>  8) & 0xFFU);
    out[2] = (uint8_t)((v >> 16) & 0xFFU);
    out[3] = (uint8_t)((v >> 24) & 0xFFU);
}

/*
 * Build the 26-byte DisplayLink vendor firmware descriptor (type 0x5F).
 *
 * Includes the 3 TLV keys recognized by Windows DisplayLink 11.x and Linux `udl`:
 *   - 0x0200 MaxArea   (proto->sku_pixel_limit = 2,500,000 px)
 *   - 0x0201 MaxWidth  (DL165_MAX_WIDTH = 2048 px)
 *   - 0x0202 MaxHeight (DL165_MAX_HEIGHT = 2048 px, allows portrait modes)
 */
static void build_vendor_desc(const dl165_proto_t *proto,
                              uint8_t desc[DL165_VENDOR_DESC_SIZE])
{
    desc[0] = DL165_VENDOR_DESC_SIZE;
    desc[1] = DL165_DESC_TYPE_VENDOR;
    desc[2] = 0x01U; /* version = 0x0001 (LE16) */
    desc[3] = 0x00U;
    desc[4] = (uint8_t)(DL165_VENDOR_DESC_SIZE - 2U);

    /* TLV 1: MaxArea (0x0200) */
    desc[5] = 0x00U;
    desc[6] = 0x02U;
    desc[7] = 0x04U;
    put_le32_bytes(&desc[8], proto->sku_pixel_limit);

    /* TLV 2: MaxWidth (0x0201) */
    desc[12] = 0x01U;
    desc[13] = 0x02U;
    desc[14] = 0x04U;
    put_le32_bytes(&desc[15], DL165_MAX_WIDTH);

    /* TLV 3: MaxHeight (0x0202) */
    desc[19] = 0x02U;
    desc[20] = 0x02U;
    desc[21] = 0x04U;
    put_le32_bytes(&desc[22], DL165_MAX_HEIGHT);
}

/*
 * DisplayLink CRC checksum over `desc[2..end]` (polynomial 0x101E), returned
 * by vendor EP0 request `0xC0 0x05` to verify the `0x5F` firmware descriptor.
 */
static uint32_t compute_vendor_desc_checksum(const uint8_t *bytes, size_t len)
{
    uint32_t checksum = 0U;
    for (size_t i = 0U; i < len; i++) {
        uint32_t value = (uint32_t)bytes[i];
        checksum = (((value ^ checksum) & 1U) ? 0x101EU : 0U) ^ checksum;
        checksum = ((((value >> 1) ^ (checksum >> 1)) & 1U) ? 0x101EU : 0U) ^ (checksum >> 1);
        checksum = ((((value >> 2) ^ (checksum >> 1)) & 1U) ? 0x101EU : 0U) ^ (checksum >> 1);
        checksum = ((((value >> 3) ^ (checksum >> 1)) & 1U) ? 0x101EU : 0U) ^ (checksum >> 1);
        checksum = ((((value >> 4) ^ (checksum >> 1)) & 1U) ? 0x101EU : 0U) ^ (checksum >> 1);
        checksum = ((((value >> 5) ^ (checksum >> 1)) & 1U) ? 0x101EU : 0U) ^ (checksum >> 1);
        checksum = ((((value >> 6) ^ (checksum >> 1)) & 1U) ? 0x101EU : 0U) ^ (checksum >> 1);
        checksum = (((((value >> 7) ^ (checksum >> 1)) & 1U) ? 0x101EU : 0U) ^ (checksum >> 1)) >> 1;
    }
    return checksum;
}

int dl165_proto_handle_ep0(dl165_proto_t *proto,
                           uint8_t bmRequestType,
                           uint8_t bRequest,
                           uint16_t wValue,
                           uint16_t wIndex,
                           uint16_t wLength,
                           uint8_t *out_buf,
                           size_t out_cap)
{
    const bool is_in = (bmRequestType & 0x80U) != 0U;
    const uint8_t req_type = (uint8_t)((bmRequestType >> 5) & 0x03U); /* 0=Std, 2=Vendor */

    /*
     * 1. Vendor Firmware Descriptor (Standard GET_DESCRIPTOR, type 0x5F).
     *    Returns 26 bytes with MaxArea (0x0200), MaxWidth (0x0201), and
     *    MaxHeight (0x0202) — accepted by both Linux `udl` and Windows 11.x.
     */
    if (is_in && req_type == 0U && bRequest == DL165_USB_REQ_GET_DESCRIPTOR &&
        ((wValue >> 8) == DL165_DESC_TYPE_VENDOR)) {
        uint8_t desc[DL165_VENDOR_DESC_SIZE];
        build_vendor_desc(proto, desc);

        size_t n = sizeof(desc);
        if (n > wLength) n = wLength;
        if (n > out_cap) n = out_cap;
        memcpy(out_buf, desc, n);
        return (int)n;
    }

    /*
     * 2. Standard Channel Select / Encryption Key (Vendor OUT, bRequest 0x12)
     *    and auxiliary vendor OUT request 0x14.
     */
    if (!is_in && req_type == 2U &&
        (bRequest == DL165_USB_REQ_SELECT_CHANNEL || bRequest == DL165_USB_REQ_UNKNOWN_14)) {
        if (bRequest == DL165_USB_REQ_SELECT_CHANNEL) {
            proto->channel_selected = true;
        }
        return 0;
    }

    /*
     * 3. EDID Read (Vendor IN, bRequest 0x02).
     *    - Linux `udl` (`wIndex = 0x00A1`, `wValue = offset << 8`, `wLength = 2`):
     *        returns [0x00, edid[offset]].
     *    - Windows DisplayLink (`wIndex = 0x10A1`, `wValue = big-endian offset`,
     *        `wLength = count + 1`): returns [0x00, edid[offset..offset+count-1]].
     *    If the requested range extends past the 128-byte EDID block, respond
     *    with status byte 0x01 (NACK = no extension block) and zeroes.
     */
    if (is_in && req_type == 2U && bRequest == DL165_USB_REQ_EDID_READ) {
        if (wLength == 0U || out_cap == 0U) {
            return 0;
        }
        size_t n = (size_t)wLength;
        if (n > out_cap) n = out_cap;
        uint16_t edid_offset = (wIndex == 0x10A1U)
            ? (uint16_t)(((wValue & 0xFFU) << 8) | (wValue >> 8))
            : (uint16_t)(wValue >> 8);
        size_t data_len = n - 1U;
        if ((size_t)edid_offset > DL165_EDID_SIZE ||
            data_len > DL165_EDID_SIZE - (size_t)edid_offset) {
            memset(out_buf, 0, n);
            out_buf[0] = 0x01U; /* NACK / past end of EDID */
            return (int)n;
        }
        out_buf[0] = 0x00U;
        if (data_len > 0U) {
            memcpy(&out_buf[1], &proto->edid[edid_offset], data_len);
        }
        return (int)n;
    }

    /*
     * 4. RAM Write (Vendor OUT, bRequest 0x03, wIndex = start address).
     *    Accept here; `dl165_proto_handle_ep0_out_data()` stores bytes into
     *    `ram_window` (0xC000..0xCFFF) and applies writes to 0xC300..0xC3FF.
     */
    if (!is_in && req_type == 2U && bRequest == DL165_USB_REQ_RAM_WRITE) {
        return 0;
    }

    /*
     * 5. RAM Read (Vendor IN, bRequest 0x04, wIndex = start address).
     *    Backed by `ram_window` (0xC000..0xCFFF); 0xC300..0xC3FF mirrors regs.
     */
    if (is_in && req_type == 2U && bRequest == DL165_USB_REQ_RAM_READ) {
        size_t n = (size_t)wLength;
        if (n > out_cap) n = out_cap;
        for (size_t i = 0U; i < n; i++) {
            uint32_t addr = (uint32_t)wIndex + (uint32_t)i;
            if (addr >= DL165_RAM_WINDOW_BASE &&
                addr < DL165_RAM_WINDOW_BASE + DL165_RAM_WINDOW_SIZE) {
                out_buf[i] = proto->ram_window[addr - DL165_RAM_WINDOW_BASE];
            } else {
                out_buf[i] = 0x00U;
            }
        }
        return (int)n;
    }

    /*
     * 6. Verify 0x5F Vendor Descriptor Checksum (Vendor IN, bRequest 0x05, len 4).
     */
    if (is_in && req_type == 2U && bRequest == DL165_USB_REQ_DESC_VERIFY) {
        uint8_t desc[DL165_VENDOR_DESC_SIZE];
        build_vendor_desc(proto, desc);
        uint32_t csum = compute_vendor_desc_checksum(&desc[2], sizeof(desc) - 2U);
        uint8_t reply[4];
        put_le32_bytes(reply, csum);

        size_t n = sizeof(reply);
        if (n > wLength) n = wLength;
        if (n > out_cap) n = out_cap;
        memcpy(out_buf, reply, n);
        return (int)n;
    }

    /*
     * 7. Device Status / Capabilities (Vendor IN, bRequest 0x06, wLength = 4).
     *    Matches ZeroKVM's verified Windows flags word:
     *      bits 31..30 = 11 (ASIC)
     *      bits 29..28 = 11 (Standalone boot)
     *      bits 18..16 = current blanking mode (`regs[0x1F] & 0x07`)
     *      bits 15..12 = 0x5 (expected by Windows DisplayLink 11.x)
     *      bit  0      = 0 (no reconfiguration required)
     */
    if (is_in && req_type == 2U && bRequest == DL165_USB_REQ_GET_STATUS) {
        uint32_t status = 0xF0005000U |
                          (((uint32_t)proto->regs[DL165_REG_BLANKMODE] & 0x07U) << 16);
        uint8_t reply[4];
        put_le32_bytes(reply, status);

        size_t n = sizeof(reply);
        if (n > wLength) n = wLength;
        if (n > out_cap) n = out_cap;
        memcpy(out_buf, reply, n);
        return (int)n;
    }

    /* Unknown/unhandled control request: caller will stall EP0. */
    return -1;
}

void dl165_proto_handle_ep0_out_data(dl165_proto_t *proto,
                                     uint8_t bRequest,
                                     uint16_t wValue,
                                     uint16_t wIndex,
                                     const uint8_t *data,
                                     size_t len)
{
    (void)wValue;
    if (!proto || !data || len == 0U) {
        return;
    }
    if (bRequest == DL165_USB_REQ_RAM_WRITE) {
        for (size_t i = 0U; i < len; i++) {
            uint32_t addr = (uint32_t)wIndex + (uint32_t)i;
            if (addr >= DL165_RAM_WINDOW_BASE &&
                addr < DL165_RAM_WINDOW_BASE + DL165_RAM_WINDOW_SIZE) {
                proto->ram_window[addr - DL165_RAM_WINDOW_BASE] = data[i];
                if (addr >= 0xC300U && addr <= 0xC3FFU) {
                    dl165_apply_register_write(proto, (uint8_t)(addr - 0xC300U), data[i]);
                }
            }
        }
    }
}
