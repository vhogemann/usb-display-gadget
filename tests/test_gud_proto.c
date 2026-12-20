/*
 * test_gud_proto.c — Unit tests for raw LZ4 block decoder, IPC framing,
 *                    and the GUD (Generic USB Display) protocol core.
 */

#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "edid.h"
#include "framebuffer.h"
#include "gud_proto.h"
#include "lz4_block.h"
#include "usbdisp_ipc.h"

#define GUD_REQ_TYPE_IN  0xC1U /* DIR_IN  | VENDOR | INTERFACE */
#define GUD_REQ_TYPE_OUT 0x41U /* DIR_OUT | VENDOR | INTERFACE */

static void put_le16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xFFU);
    p[1] = (uint8_t)((v >> 8) & 0xFFU);
}

static void put_le32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFFU);
    p[1] = (uint8_t)((v >> 8) & 0xFFU);
    p[2] = (uint8_t)((v >> 16) & 0xFFU);
    p[3] = (uint8_t)((v >> 24) & 0xFFU);
}

static uint16_t get_le16(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t get_le32(const uint8_t *p)
{
    return ((uint32_t)p[0]) |
           ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static uint8_t query_status(gud_proto_t *proto)
{
    uint8_t st = 0xFFU;
    int rc = gud_proto_handle_ep0_in(proto, GUD_REQ_TYPE_IN, GUD_REQ_GET_STATUS,
                                     0U, 0U, 1U, &st, 1U);
    assert(rc == 1);
    return st;
}

static void test_lz4_basic_and_rle(void)
{
    uint8_t out[1024];

    /* 1. Empty input. */
    assert(lz4_block_decompress(NULL, 0U, out, sizeof(out)) == 0);
    assert(lz4_block_decompress(NULL, 0U, NULL, 0U) == 0);

    /* 2. Literals only: "Hello" (token = 5 << 4 = 0x50). */
    const uint8_t lit_only[] = { 0x50, 'H', 'e', 'l', 'l', 'o' };
    int n = lz4_block_decompress(lit_only, sizeof(lit_only), out, sizeof(out));
    assert(n == 5);
    assert(memcmp(out, "Hello", 5U) == 0);

    /* 3. Literals + non-overlapping back-reference: "ABCD" + copy offset=4 len=4 -> "ABCDABCD". */
    const uint8_t lit_match[] = { 0x40, 'A', 'B', 'C', 'D', 0x04, 0x00 };
    n = lz4_block_decompress(lit_match, sizeof(lit_match), out, sizeof(out));
    assert(n == 8);
    assert(memcmp(out, "ABCDABCD", 8U) == 0);

    /* 4. Overlapping RLE with offset=1: "A" + repeat 9 bytes -> 10 x 'A'. */
    const uint8_t rle1[] = { 0x15, 'A', 0x01, 0x00 }; /* lit=1, match=5+4=9 */
    n = lz4_block_decompress(rle1, sizeof(rle1), out, sizeof(out));
    assert(n == 10);
    for (int i = 0; i < 10; i++) {
        assert(out[i] == 'A');
    }

    /* 5. Overlapping RLE with offset=2 (RGB565 pixel repeat: 0x1F, 0xF8 repeated 6 total pixels = 12 bytes). */
    const uint8_t rle2[] = { 0x26, 0x1F, 0xF8, 0x02, 0x00 }; /* lit=2, match=6+4=10 */
    n = lz4_block_decompress(rle2, sizeof(rle2), out, sizeof(out));
    assert(n == 12);
    for (int i = 0; i < 12; i += 2) {
        assert(out[i] == 0x1F && out[i + 1] == 0xF8);
    }

    /* 6. Extended literal length >= 15 and >= 270. */
    uint8_t ext_lit[3 + 275];
    ext_lit[0] = 0xF0;
    ext_lit[1] = 0xFF; /* 15 + 255 = 270 */
    ext_lit[2] = 0x05; /* + 5 = 275 */
    for (size_t i = 0U; i < 275U; i++) {
        ext_lit[3U + i] = (uint8_t)(i & 0xFFU);
    }
    n = lz4_block_decompress(ext_lit, 3U + 275U, out, sizeof(out));
    assert(n == 275);
    assert(memcmp(out, &ext_lit[3], 275U) == 0);

    /* 7. Extended match length >= 19 and >= 274. */
    const uint8_t ext_match[] = {
        0x2F, 0xAA, 0x55, /* lit=2, match nibble=15 (base 19) */
        0x02, 0x00,       /* offset=2 */
        0xFF, 0x01        /* +255 + 1 = 275 match bytes -> total 277 bytes */
    };
    n = lz4_block_decompress(ext_match, sizeof(ext_match), out, sizeof(out));
    assert(n == 277);
    for (int i = 0; i < 276; i += 2) {
        assert(out[i] == 0xAA && out[i + 1] == 0x55);
    }
    assert(out[276] == 0xAA);

    /* 8. Long RLE fast paths: offset=1 (37 B), offset=2 (35 B odd), offset=4 (35 B odd). */
    const uint8_t rle1_long[] = { 0x1F, 0x5A, 0x01, 0x00, 17 }; /* 1 + (15+4+17) = 37 */
    n = lz4_block_decompress(rle1_long, sizeof(rle1_long), out, sizeof(out));
    assert(n == 37);
    for (int i = 0; i < 37; i++) {
        assert(out[i] == 0x5A);
    }

    const uint8_t rle2_long[] = { 0x2F, 0x34, 0x12, 0x02, 0x00, 14 }; /* 2 + (19+14) = 35 */
    n = lz4_block_decompress(rle2_long, sizeof(rle2_long), out, sizeof(out));
    assert(n == 35);
    for (int i = 0; i < 35; i++) {
        assert(out[i] == ((i & 1) ? 0x12 : 0x34));
    }

    const uint8_t rle4_long[] = { 0x4F, 0x11, 0x22, 0x33, 0x44, 0x04, 0x00, 12 }; /* 4 + (19+12) = 35 */
    n = lz4_block_decompress(rle4_long, sizeof(rle4_long), out, sizeof(out));
    assert(n == 35);
    const uint8_t pat4[4] = { 0x11, 0x22, 0x33, 0x44 };
    for (int i = 0; i < 35; i++) {
        assert(out[i] == pat4[i & 3]);
    }

    printf("  [PASS] lz4_block_decompress (literals, back-ref, RLE1/2/4 fast paths, ext lengths)\n");
}

static void test_lz4_errors(void)
{
    uint8_t out[32];

    /* NULL checks. */
    const uint8_t one_byte[] = { 0x10, 0x41 };
    assert(lz4_block_decompress(NULL, 2U, out, sizeof(out)) == -1);
    assert(lz4_block_decompress(one_byte, sizeof(one_byte), NULL, sizeof(out)) == -1);
    assert(lz4_block_decompress(NULL, 0U, NULL, 1U) == -1);

    /* Truncated literals. */
    const uint8_t trunc_lit[] = { 0x40, 'A', 'B' };
    assert(lz4_block_decompress(trunc_lit, sizeof(trunc_lit), out, sizeof(out)) == -1);

    /* Truncated extended literal length. */
    const uint8_t trunc_ext_lit[] = { 0xF0, 0xFF };
    assert(lz4_block_decompress(trunc_ext_lit, sizeof(trunc_ext_lit), out, sizeof(out)) == -1);

    /* Truncated offset (only 1 byte left). */
    const uint8_t trunc_off[] = { 0x10, 'A', 0x01 };
    assert(lz4_block_decompress(trunc_off, sizeof(trunc_off), out, sizeof(out)) == -1);

    /* offset == 0. */
    const uint8_t zero_off[] = { 0x10, 'A', 0x00, 0x00 };
    assert(lz4_block_decompress(zero_off, sizeof(zero_off), out, sizeof(out)) == -1);

    /* offset > dst_pos. */
    const uint8_t oob_off[] = { 0x10, 'A', 0x02, 0x00 };
    assert(lz4_block_decompress(oob_off, sizeof(oob_off), out, sizeof(out)) == -1);

    /* Truncated extended match length. */
    const uint8_t trunc_ext_match[] = { 0x1F, 'A', 0x01, 0x00, 0xFF };
    assert(lz4_block_decompress(trunc_ext_match, sizeof(trunc_ext_match), out, sizeof(out)) == -1);

    /* Output buffer overflow (literals and match). */
    const uint8_t ovf_lit[] = { 0x40, 'A', 'B', 'C', 'D' };
    assert(lz4_block_decompress(ovf_lit, sizeof(ovf_lit), out, 3U) == -1);

    const uint8_t ovf_match[] = { 0x15, 'A', 0x01, 0x00 }; /* needs 10 bytes */
    assert(lz4_block_decompress(ovf_match, sizeof(ovf_match), out, 9U) == -1);

    printf("  [PASS] lz4_block_decompress error handling\n");
}

static void test_ipc_framing(void)
{
    uint8_t wire[USBDISP_IPC_HEADER_SIZE];
    usbdisp_ipc_header_t in = {
        .magic = USBDISP_IPC_MAGIC,
        .type = USBDISP_IPC_RECT,
        .flags = USBDISP_IPC_FLAG_LZ4,
        .x = 12U,
        .y = 34U,
        .width = 640U,
        .height = 480U,
        .payload_len = 12345U,
    };
    usbdisp_ipc_pack(&in, wire);
    assert(wire[0] == 'G' && wire[1] == 'U' && wire[2] == 'D' && wire[3] == '1');

    usbdisp_ipc_header_t out;
    assert(usbdisp_ipc_unpack(wire, &out) == 0);
    assert(out.magic == USBDISP_IPC_MAGIC);
    assert(out.type == USBDISP_IPC_RECT);
    assert(out.flags == USBDISP_IPC_FLAG_LZ4);
    assert(out.x == 12U && out.y == 34U);
    assert(out.width == 640U && out.height == 480U);
    assert(out.payload_len == 12345U);

    /* MODE and BLANK round-trips. */
    in.type = USBDISP_IPC_MODE;
    in.flags = 0U;
    in.payload_len = 0U;
    usbdisp_ipc_pack(&in, wire);
    assert(usbdisp_ipc_unpack(wire, &out) == 0);
    assert(out.type == USBDISP_IPC_MODE && out.payload_len == 0U);

    in.type = USBDISP_IPC_BLANK;
    in.flags = USBDISP_IPC_FLAG_BLANKED;
    usbdisp_ipc_pack(&in, wire);
    assert(usbdisp_ipc_unpack(wire, &out) == 0);
    assert(out.type == USBDISP_IPC_BLANK && out.flags == USBDISP_IPC_FLAG_BLANKED);

    /* Bad magic rejected. */
    wire[0] = 'X';
    assert(usbdisp_ipc_unpack(wire, &out) == -1);

    printf("  [PASS] usbdisp_ipc pack/unpack\n");
}

static void test_gud_ep0_in(void)
{
    const size_t cap = (size_t)DL165_MAX_WIDTH * (size_t)DL165_MAX_HEIGHT;
    uint16_t *storage = calloc(cap, sizeof(uint16_t));
    assert(storage != NULL);

    dl165_fb_t fb;
    dl165_fb_init(&fb, storage, cap, 1280U, 800U);

    gud_proto_t proto;
    gud_proto_init(&proto, &fb, 1280U, 800U, 60U);

    uint8_t buf[256];

    /* Wrong recipient (device 0xC0 instead of interface 0xC1) rejected. */
    assert(gud_proto_handle_ep0_in(&proto, 0xC0U, GUD_REQ_GET_DESCRIPTOR,
                                   0U, 0U, 30U, buf, sizeof(buf)) == -1);

    /* GET_DESCRIPTOR: exact 30 bytes. */
    int rc = gud_proto_handle_ep0_in(&proto, GUD_REQ_TYPE_IN, GUD_REQ_GET_DESCRIPTOR,
                                     0U, 0U, 64U, buf, sizeof(buf));
    assert(rc == (int)GUD_DESCRIPTOR_SIZE);
    assert(get_le32(&buf[0]) == GUD_DISPLAY_MAGIC);
    assert(buf[4] == GUD_PROTOCOL_VERSION);
    assert(get_le32(&buf[5]) == GUD_DISPLAY_FLAG_STATUS_ON_SET);
    assert(buf[9] == GUD_COMPRESSION_LZ4);
    assert(get_le32(&buf[10]) == GUD_MAX_BUFFER_SIZE);
    assert(get_le32(&buf[14]) == GUD_MIN_WIDTH);
    assert(get_le32(&buf[18]) == GUD_MAX_WIDTH);
    assert(get_le32(&buf[22]) == GUD_MIN_HEIGHT);
    assert(get_le32(&buf[26]) == GUD_MAX_HEIGHT);

    /* GET_FORMATS: RGB565. */
    rc = gud_proto_handle_ep0_in(&proto, GUD_REQ_TYPE_IN, GUD_REQ_GET_FORMATS,
                                 0U, 0U, 32U, buf, sizeof(buf));
    assert(rc == 1 && buf[0] == GUD_PIXEL_FORMAT_RGB565);

    /* GET_PROPERTIES: 10 zero bytes (avoids MT8173 0-byte EP0 IN ZLP timeout). */
    memset(buf, 0xAA, GUD_PROPERTY_SIZE);
    rc = gud_proto_handle_ep0_in(&proto, GUD_REQ_TYPE_IN, GUD_REQ_GET_PROPERTIES,
                                 0U, 0U, 320U, buf, sizeof(buf));
    assert(rc == (int)GUD_PROPERTY_SIZE);
    for (size_t i = 0U; i < GUD_PROPERTY_SIZE; i++) {
        assert(buf[i] == 0U);
    }

    /* GET_CONNECTORS: 5 bytes, PANEL, flags=0. */
    rc = gud_proto_handle_ep0_in(&proto, GUD_REQ_TYPE_IN, GUD_REQ_GET_CONNECTORS,
                                 0U, 0U, 160U, buf, sizeof(buf));
    assert(rc == (int)GUD_CONNECTOR_DESC_SIZE);
    assert(buf[0] == GUD_CONNECTOR_TYPE_PANEL && get_le32(&buf[1]) == 0U);

    /* GET_CONNECTOR_PROPERTIES: 10 zero bytes for connector 0, error for connector 1. */
    memset(buf, 0xAA, GUD_PROPERTY_SIZE);
    rc = gud_proto_handle_ep0_in(&proto, GUD_REQ_TYPE_IN, GUD_REQ_GET_CONNECTOR_PROPERTIES,
                                 0U, 0U, 320U, buf, sizeof(buf));
    assert(rc == (int)GUD_PROPERTY_SIZE);
    for (size_t i = 0U; i < GUD_PROPERTY_SIZE; i++) {
        assert(buf[i] == 0U);
    }
    rc = gud_proto_handle_ep0_in(&proto, GUD_REQ_TYPE_IN, GUD_REQ_GET_CONNECTOR_PROPERTIES,
                                 1U, 0U, 320U, buf, sizeof(buf));
    assert(rc == -1 && query_status(&proto) == GUD_STATUS_INVALID_PARAMETER);

    /* GET_CONNECTOR_STATUS: CONNECTED. */
    rc = gud_proto_handle_ep0_in(&proto, GUD_REQ_TYPE_IN, GUD_REQ_GET_CONNECTOR_STATUS,
                                 0U, 0U, 1U, buf, sizeof(buf));
    assert(rc == 1 && buf[0] == GUD_CONNECTOR_STATUS_CONNECTED);

    /* GET_CONNECTOR_MODES (landscape): 2 modes = 48 bytes. */
    rc = gud_proto_handle_ep0_in(&proto, GUD_REQ_TYPE_IN, GUD_REQ_GET_CONNECTOR_MODES,
                                 0U, 0U, 256U, buf, sizeof(buf));
    assert(rc == (int)(2U * GUD_DISPLAY_MODE_SIZE));
    assert(get_le16(&buf[4]) == 1280U && get_le16(&buf[12]) == 800U);
    assert((get_le32(&buf[20]) & GUD_DISPLAY_MODE_FLAG_PREFERRED) != 0U);
    assert(get_le16(&buf[24 + 4]) == 1920U && get_le16(&buf[24 + 12]) == 1200U);

    /* GET_CONNECTOR_EDID: valid 128-byte EDID. */
    rc = gud_proto_handle_ep0_in(&proto, GUD_REQ_TYPE_IN, GUD_REQ_GET_CONNECTOR_EDID,
                                 0U, 0U, 256U, buf, sizeof(buf));
    assert(rc == DL165_EDID_SIZE);
    assert(dl165_edid_validate(buf) == 1);

    /* Unknown IN request. */
    rc = gud_proto_handle_ep0_in(&proto, GUD_REQ_TYPE_IN, 0x7FU,
                                 0U, 0U, 1U, buf, sizeof(buf));
    assert(rc == -1 && query_status(&proto) == GUD_STATUS_REQUEST_NOT_SUPPORTED);

    /* Portrait mode check. */
    gud_proto_init(&proto, &fb, 800U, 1280U, 60U);
    rc = gud_proto_handle_ep0_in(&proto, GUD_REQ_TYPE_IN, GUD_REQ_GET_CONNECTOR_MODES,
                                 0U, 0U, 256U, buf, sizeof(buf));
    assert(rc == (int)(2U * GUD_DISPLAY_MODE_SIZE));
    assert(get_le16(&buf[4]) == 800U && get_le16(&buf[12]) == 1280U);
    assert(get_le16(&buf[24 + 4]) == 1200U && get_le16(&buf[24 + 12]) == 1920U);

    free(storage);
    printf("  [PASS] gud_proto EP0 IN requests\n");
}

static void test_gud_ep0_out_and_apply_rect(void)
{
    const size_t cap = (size_t)DL165_MAX_WIDTH * (size_t)DL165_MAX_HEIGHT;
    uint16_t *storage = calloc(cap, sizeof(uint16_t));
    assert(storage != NULL);

    dl165_fb_t fb;
    dl165_fb_init(&fb, storage, cap, 1280U, 800U);

    gud_proto_t proto;
    gud_proto_init(&proto, &fb, 1280U, 800U, 60U);

    /* FORCE_DETECT. */
    int evt = gud_proto_handle_ep0_out(&proto, GUD_REQ_TYPE_OUT,
                                       GUD_REQ_SET_CONNECTOR_FORCE_DETECT,
                                       0U, 0U, NULL, 0U);
    assert(evt == GUD_EVT_NONE && query_status(&proto) == GUD_STATUS_OK);

    /* SET_STATE_CHECK (valid 1920x1200 RGB565 with 1 property = 36 bytes). */
    uint8_t state[GUD_STATE_BASE_SIZE + GUD_PROPERTY_SIZE];
    memset(state, 0, sizeof(state));
    put_le16(&state[4], 1920U);
    put_le16(&state[12], 1200U);
    state[24] = GUD_PIXEL_FORMAT_RGB565;
    state[25] = 0U;
    evt = gud_proto_handle_ep0_out(&proto, GUD_REQ_TYPE_OUT,
                                   GUD_REQ_SET_STATE_CHECK,
                                   0U, 0U, state, sizeof(state));
    assert(evt == GUD_EVT_NONE && query_status(&proto) == GUD_STATUS_OK);

    /* Invalid format rejected. */
    state[24] = 0x80U;
    evt = gud_proto_handle_ep0_out(&proto, GUD_REQ_TYPE_OUT,
                                   GUD_REQ_SET_STATE_CHECK,
                                   0U, 0U, state, sizeof(state));
    assert(evt == GUD_EVT_ERROR && query_status(&proto) == GUD_STATUS_INVALID_PARAMETER);

    /* Invalid connector rejected. */
    state[24] = GUD_PIXEL_FORMAT_RGB565;
    state[25] = 1U;
    evt = gud_proto_handle_ep0_out(&proto, GUD_REQ_TYPE_OUT,
                                   GUD_REQ_SET_STATE_CHECK,
                                   0U, 0U, state, sizeof(state));
    assert(evt == GUD_EVT_ERROR && query_status(&proto) == GUD_STATUS_INVALID_PARAMETER);

    /* Invalid trailing property length rejected. */
    state[25] = 0U;
    evt = gud_proto_handle_ep0_out(&proto, GUD_REQ_TYPE_OUT,
                                   GUD_REQ_SET_STATE_CHECK,
                                   0U, 0U, state, GUD_STATE_BASE_SIZE + 3U);
    assert(evt == GUD_EVT_ERROR && query_status(&proto) == GUD_STATUS_PROTOCOL_ERROR);

    /* Re-apply valid check (1280x800) and commit. */
    put_le16(&state[4], 1280U);
    put_le16(&state[12], 800U);
    evt = gud_proto_handle_ep0_out(&proto, GUD_REQ_TYPE_OUT,
                                   GUD_REQ_SET_STATE_CHECK,
                                   0U, 0U, state, GUD_STATE_BASE_SIZE);
    assert(evt == GUD_EVT_NONE);
    evt = gud_proto_handle_ep0_out(&proto, GUD_REQ_TYPE_OUT,
                                   GUD_REQ_SET_STATE_COMMIT,
                                   0U, 0U, NULL, 0U);
    assert(evt == GUD_EVT_MODE_CHANGED && fb.width == 1280U && fb.height == 800U);

    /* SET_BUFFER (raw 4x3 = 24 bytes). */
    uint8_t sbuf[GUD_SET_BUFFER_SIZE];
    put_le32(&sbuf[0], 10U);
    put_le32(&sbuf[4], 20U);
    put_le32(&sbuf[8], 4U);
    put_le32(&sbuf[12], 3U);
    put_le32(&sbuf[16], 24U);
    sbuf[20] = 0U;
    put_le32(&sbuf[21], 0U);
    evt = gud_proto_handle_ep0_out(&proto, GUD_REQ_TYPE_OUT, GUD_REQ_SET_BUFFER,
                                   0U, 0U, sbuf, sizeof(sbuf));
    assert(evt == GUD_EVT_BUFFER_ARMED && proto.pending_buf.wire_length == 24U);

    /* SET_BUFFER (LZ4). */
    sbuf[20] = GUD_COMPRESSION_LZ4;
    put_le32(&sbuf[21], 5U);
    evt = gud_proto_handle_ep0_out(&proto, GUD_REQ_TYPE_OUT, GUD_REQ_SET_BUFFER,
                                   0U, 0U, sbuf, sizeof(sbuf));
    assert(evt == GUD_EVT_BUFFER_ARMED && proto.pending_buf.wire_length == 5U);

    /* SET_BUFFER errors: unknown compression, length mismatch, OOB, >5 MiB. */
    sbuf[20] = 0x02U;
    assert(gud_proto_handle_ep0_out(&proto, GUD_REQ_TYPE_OUT, GUD_REQ_SET_BUFFER,
                                    0U, 0U, sbuf, sizeof(sbuf)) == GUD_EVT_ERROR);
    sbuf[20] = 0U;
    put_le32(&sbuf[16], 22U); /* wrong byte length */
    assert(gud_proto_handle_ep0_out(&proto, GUD_REQ_TYPE_OUT, GUD_REQ_SET_BUFFER,
                                    0U, 0U, sbuf, sizeof(sbuf)) == GUD_EVT_ERROR);
    put_le32(&sbuf[0], 1278U); /* OOB: 1278 + 4 > 1280 */
    put_le32(&sbuf[16], 24U);
    assert(gud_proto_handle_ep0_out(&proto, GUD_REQ_TYPE_OUT, GUD_REQ_SET_BUFFER,
                                    0U, 0U, sbuf, sizeof(sbuf)) == GUD_EVT_ERROR);

    /* Full 1920x1200 RGB565 (4.4 MiB <= 5 MiB) accepted; >5 MiB rejected. */
    dl165_fb_resize(&fb, 2048U, 2048U);
    put_le32(&sbuf[0], 0U);
    put_le32(&sbuf[4], 0U);
    put_le32(&sbuf[8], 1920U);
    put_le32(&sbuf[12], 1200U);
    put_le32(&sbuf[16], 1920U * 1200U * 2U); /* 4,608,000 B <= 5 MiB */
    assert(gud_proto_handle_ep0_out(&proto, GUD_REQ_TYPE_OUT, GUD_REQ_SET_BUFFER,
                                    0U, 0U, sbuf, sizeof(sbuf)) == GUD_EVT_BUFFER_ARMED);
    put_le32(&sbuf[8], 2048U);
    put_le32(&sbuf[12], 2048U);
    put_le32(&sbuf[16], 2048U * 2048U * 2U); /* 8 MiB > 5 MiB */
    assert(gud_proto_handle_ep0_out(&proto, GUD_REQ_TYPE_OUT, GUD_REQ_SET_BUFFER,
                                    0U, 0U, sbuf, sizeof(sbuf)) == GUD_EVT_ERROR);
    dl165_fb_resize(&fb, 1280U, 800U);

    /* Apply raw partial rect. */
    dl165_fb_reset_dirty(&fb);
    uint8_t raw_rect[4U * 3U * 2U];
    for (size_t i = 0U; i < 12U; i++) {
        put_le16(&raw_rect[i * 2U], (uint16_t)(0x1000U + i));
    }
    assert(gud_proto_apply_rect(&fb, 10U, 20U, 4U, 3U, false,
                                raw_rect, sizeof(raw_rect), NULL, 0U) == 0);
    assert(fb.has_dirty && fb.dirty_x1 == 10U && fb.dirty_y1 == 20U &&
           fb.dirty_x2 == 14U && fb.dirty_y2 == 23U);
    assert(fb.pixels[20U * 1280U + 10U] == 0x1000U);
    assert(fb.pixels[22U * 1280U + 13U] == 0x100BU);

    /* Apply LZ4 RLE RGB565 rect (4x2 = 8 pixels = 16 bytes of 0xF800). */
    const uint8_t lz4_rle[] = { 0x2A, 0x00, 0xF8, 0x02, 0x00 }; /* lit=2, match=10+4=14 */
    uint8_t scratch[64];
    dl165_fb_reset_dirty(&fb);
    assert(gud_proto_apply_rect(&fb, 100U, 50U, 4U, 2U, true,
                                lz4_rle, sizeof(lz4_rle), scratch, sizeof(scratch)) == 0);
    assert(fb.pixels[50U * 1280U + 100U] == 0xF800U);
    assert(fb.pixels[51U * 1280U + 103U] == 0xF800U);
    assert(fb.dirty_x1 == 100U && fb.dirty_y1 == 50U &&
           fb.dirty_x2 == 104U && fb.dirty_y2 == 52U);

    /* Corrupt LZ4 and OOB rejected. */
    const uint8_t bad_lz4[] = { 0x10, 0xAA, 0x00, 0x00 };
    assert(gud_proto_apply_rect(&fb, 0U, 0U, 4U, 2U, true,
                                bad_lz4, sizeof(bad_lz4), scratch, sizeof(scratch)) == -1);
    assert(gud_proto_apply_rect(&fb, 1279U, 0U, 4U, 2U, false,
                                raw_rect, 16U, NULL, 0U) == -1);

    /* Direct-to-framebuffer full-width LZ4 decode (1280x4 = 10240 bytes, scratch=NULL). */
    const size_t full_bytes = 1280U * 4U * 2U; /* 10240 B */
    size_t match_rem = (full_bytes - 2U) - 19U;
    uint8_t full_lz4[5U + 64U];
    size_t p = 0U;
    full_lz4[p++] = 0x2F;
    full_lz4[p++] = 0xE0; /* RGB565 0x07E0 (green) LE */
    full_lz4[p++] = 0x07;
    full_lz4[p++] = 0x02; /* offset = 2 */
    full_lz4[p++] = 0x00;
    while (match_rem >= 255U) {
        full_lz4[p++] = 0xFFU;
        match_rem -= 255U;
    }
    full_lz4[p++] = (uint8_t)match_rem;
    dl165_fb_reset_dirty(&fb);
    assert(gud_proto_apply_rect(&fb, 0U, 10U, 1280U, 4U, true,
                                full_lz4, p, NULL, 0U) == 0);
    assert(fb.pixels[10U * 1280U + 0U] == 0x07E0U);
    assert(fb.pixels[13U * 1280U + 1279U] == 0x07E0U);
    assert(fb.has_dirty && fb.dirty_x1 == 0U && fb.dirty_y1 == 10U &&
           fb.dirty_x2 == 1280U && fb.dirty_y2 == 14U);

    /* SET_DISPLAY_ENABLE(0) blanks & clears pixels; (1) unblanks. */
    uint8_t off = 0U;
    uint8_t on = 1U;
    evt = gud_proto_handle_ep0_out(&proto, GUD_REQ_TYPE_OUT,
                                   GUD_REQ_SET_DISPLAY_ENABLE,
                                   0U, 0U, &off, 1U);
    assert(evt == GUD_EVT_BLANK_CHANGED && fb.blanked);
    assert(fb.pixels[20U * 1280U + 10U] == 0x0000U);

    evt = gud_proto_handle_ep0_out(&proto, GUD_REQ_TYPE_OUT,
                                   GUD_REQ_SET_DISPLAY_ENABLE,
                                   0U, 0U, &on, 1U);
    assert(evt == GUD_EVT_BLANK_CHANGED && !fb.blanked);

    /* SET_CONTROLLER_ENABLE(0) also blanks. */
    evt = gud_proto_handle_ep0_out(&proto, GUD_REQ_TYPE_OUT,
                                   GUD_REQ_SET_CONTROLLER_ENABLE,
                                   0U, 0U, &off, 1U);
    assert(evt == GUD_EVT_BLANK_CHANGED && fb.blanked);

    free(storage);
    printf("  [PASS] gud_proto EP0 OUT & apply_rect\n");
}

int main(void)
{
    printf("Running GUD protocol unit tests...\n");
    test_lz4_basic_and_rle();
    test_lz4_errors();
    test_ipc_framing();
    test_gud_ep0_in();
    test_gud_ep0_out_and_apply_rect();
    printf("All GUD tests passed!\n");
    return 0;
}
