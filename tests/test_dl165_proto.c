/*
 * test_dl165_proto.c — Unit tests for EDID, EP0 control, and EP1 bulk decoding.
 *
 * Run via `ctest --output-on-failure` inside the build directory.
 */

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "edid.h"
#include "framebuffer.h"
#include "dl165_proto.h"

static void test_edid_generation(void)
{
    uint8_t edid[DL165_EDID_SIZE];
    assert(dl165_edid_generate(edid, 1280, 800, 60) == 0);
    assert(dl165_edid_validate(edid) == 1);

    /* Confirm DTD #1 encodes 1280x800 cleanly. */
    uint16_t h_active = (uint16_t)(edid[56] | (((uint16_t)(edid[58] >> 4)) << 8));
    uint16_t v_active = (uint16_t)(edid[59] | (((uint16_t)(edid[61] >> 4)) << 8));
    assert(h_active == 1280);
    assert(v_active == 800);

    printf("[PASS] test_edid_generation (1280x800@60, checksum valid)\n");
}

static void test_ep0_control_requests(void)
{
    uint16_t *storage = calloc(1280U * 800U, sizeof(uint16_t));
    assert(storage != NULL);

    dl165_fb_t fb;
    dl165_fb_init(&fb, storage, 1280U * 800U, 1280, 800);

    dl165_proto_t proto;
    dl165_proto_init(&proto, &fb, 1280, 800, 60);

    /* 1. Vendor firmware descriptor (GET_DESCRIPTOR type 0x5F, 26 bytes). */
    uint8_t buf[64];
    int n = dl165_proto_handle_ep0(&proto, 0x80, 0x06, 0x5F00, 0x0000, sizeof(buf),
                                   buf, sizeof(buf));
    assert(n == DL165_VENDOR_DESC_SIZE);
    assert(buf[0] == 26 && buf[1] == 0x5F && buf[2] == 0x01 && buf[4] == 24);
    assert(buf[5] == 0x00 && buf[6] == 0x02 && buf[7] == 0x04); /* MaxArea */
    assert(buf[12] == 0x01 && buf[13] == 0x02 && buf[14] == 0x04); /* MaxWidth */
    assert(buf[19] == 0x02 && buf[20] == 0x02 && buf[21] == 0x04); /* MaxHeight */

    /* 1b. Vendor descriptor checksum verification (0xC0 0x05). */
    uint8_t csum_buf[4] = {0};
    int cn = dl165_proto_handle_ep0(&proto, 0xC0, 0x05, 0x0000, 0x0002, 4,
                                    csum_buf, sizeof(csum_buf));
    assert(cn == 4);
    uint32_t csum1 = (uint32_t)csum_buf[0] | ((uint32_t)csum_buf[1] << 8) |
                     ((uint32_t)csum_buf[2] << 16) | ((uint32_t)csum_buf[3] << 24);
    assert(csum1 != 0U);
    uint8_t csum_buf2[4] = {0};
    assert(dl165_proto_handle_ep0(&proto, 0xC0, 0x05, 0x0000, 0x0002, 4,
                                  csum_buf2, sizeof(csum_buf2)) == 4);
    assert(memcmp(csum_buf, csum_buf2, 4) == 0);

    /* 2. Standard channel select (Vendor OUT, bRequest 0x12) + aux 0x14. */
    assert(!proto.channel_selected);
    assert(dl165_proto_handle_ep0(&proto, 0x40, 0x12, 0, 0, 16, buf, sizeof(buf)) == 0);
    assert(proto.channel_selected);
    assert(dl165_proto_handle_ep0(&proto, 0x40, 0x14, 0, 0, 0, buf, sizeof(buf)) == 0);

    /* 3. EDID read byte-by-byte (Vendor IN, bRequest 0x02, wValue = idx << 8). */
    uint8_t reconstructed[DL165_EDID_SIZE];
    for (uint16_t i = 0; i < DL165_EDID_SIZE; i++) {
        int r = dl165_proto_handle_ep0(&proto, 0xC0, 0x02, (uint16_t)(i << 8), 0xA1,
                                       2, buf, sizeof(buf));
        assert(r == 2);
        assert(buf[0] == 0x00);
        reconstructed[i] = buf[1];
    }
    assert(dl165_edid_validate(reconstructed) == 1);

    /* 4. Windows multi-byte EDID read (wIndex = 0x10A1, wValue = BE offset). */
    uint8_t win_edid[129];
    int wr = dl165_proto_handle_ep0(&proto, 0xC0, 0x02, 0x0000, 0x10A1,
                                    sizeof(win_edid), win_edid, sizeof(win_edid));
    assert(wr == 129);
    assert(win_edid[0] == 0x00);
    assert(dl165_edid_validate(&win_edid[1]) == 1);
    assert(memcmp(&win_edid[1], reconstructed, DL165_EDID_SIZE) == 0);

    /* Check non-zero big-endian offset (offset 0x0010 -> wValue = 0x1000). */
    uint8_t slice[5];
    wr = dl165_proto_handle_ep0(&proto, 0xC0, 0x02, 0x1000, 0x10A1,
                                sizeof(slice), slice, sizeof(slice));
    assert(wr == 5);
    assert(slice[0] == 0x00);
    assert(memcmp(&slice[1], &reconstructed[0x10], 4) == 0);

    /* Check out-of-range EDID read returns status byte 0x01 (NACK / no extension block). */
    uint8_t nack[65];
    wr = dl165_proto_handle_ep0(&proto, 0xC0, 0x02, 0x8000, 0x10A1,
                                sizeof(nack), nack, sizeof(nack));
    assert(wr == 65);
    assert(nack[0] == 0x01);

    /* 5. Windows status / capabilities query (0xC0 0x06, len 4). */
    int sr = dl165_proto_handle_ep0(&proto, 0xC0, 0x06, 0x0000, 0x0000, 4, buf, sizeof(buf));
    assert(sr == 4);
    uint32_t status = (uint32_t)buf[0] |
                      ((uint32_t)buf[1] << 8) |
                      ((uint32_t)buf[2] << 16) |
                      ((uint32_t)buf[3] << 24);
    assert(status == 0xF0005000U);

    /* 6. RAM write/read on non-register window (0xC41F) and register window (0xC31F). */
    uint8_t scratch_val = 0x5AU;
    assert(dl165_proto_handle_ep0(&proto, 0x40, 0x03, 0x0000, 0xC41F, 1, buf, sizeof(buf)) == 0);
    dl165_proto_handle_ep0_out_data(&proto, 0x03, 0x0000, 0xC41F, &scratch_val, 1);
    uint8_t scratch_rb = 0x00U;
    assert(dl165_proto_handle_ep0(&proto, 0xC0, 0x04, 0x0000, 0xC41F, 1, &scratch_rb, 1) == 1);
    assert(scratch_rb == 0x5AU);

    uint8_t reg_val = 0x01U; /* BLANKMODE = 1 */
    assert(dl165_proto_handle_ep0(&proto, 0x40, 0x03, 0x0000, 0xC31F, 1, buf, sizeof(buf)) == 0);
    dl165_proto_handle_ep0_out_data(&proto, 0x03, 0x0000, 0xC31F, &reg_val, 1);
    assert(fb.blanked);

    uint8_t readback[2];
    int rr = dl165_proto_handle_ep0(&proto, 0xC0, 0x04, 0x0000, 0xC31F, 2,
                                    readback, sizeof(readback));
    assert(rr == 2);
    assert(readback[0] == 0x01U);

    /* Verify status reflects updated blanking bits (bits 18..16 == 1). */
    sr = dl165_proto_handle_ep0(&proto, 0xC0, 0x06, 0x0000, 0x0000, 4, buf, sizeof(buf));
    assert(sr == 4);
    status = (uint32_t)buf[0] |
             ((uint32_t)buf[1] << 8) |
             ((uint32_t)buf[2] << 16) |
             ((uint32_t)buf[3] << 24);
    assert(status == 0xF0015000U);

    dl165_proto_destroy(&proto);
    free(storage);
    printf("[PASS] test_ep0_control_requests (desc 0x5F+0x05, 0x12/0x14, EDID 1B+multi+NACK, status 0x06, RAM 0x03/0x04)\n");
}

static void test_modeset_and_rlx16(void)
{
    const size_t cap = 1920U * 1200U;
    uint16_t *storage = calloc(cap, sizeof(uint16_t));
    assert(storage != NULL);

    dl165_fb_t fb;
    dl165_fb_init(&fb, storage, cap, 640, 480);

    dl165_proto_t proto;
    dl165_proto_init(&proto, &fb, 1280, 800, 60);

    /*
     * Simulate Linux `udl_modeset.c` switching to 1280x800 (0x0500 x 0x0320):
     *   unlock 0xFF=0xFF, write HPIXELS (0x0F/0x10), write VPIXELS (0x17/0x18),
     *   set blankmode=0, lock 0xFF=0x00.
     */
    const uint8_t modeset_cmds[] = {
        0xAF, 0x20, 0xFF, 0xFF,
        0xAF, 0x20, 0x0F, 0x05,
        0xAF, 0x20, 0x10, 0x00,
        0xAF, 0x20, 0x17, 0x03,
        0xAF, 0x20, 0x18, 0x20,
        0xAF, 0x20, 0x1F, 0x00,
        0xAF, 0x20, 0xFF, 0x00,
        0xAF /* trailing no-op pad */
    };
    dl165_proto_feed_bulk(&proto, modeset_cmds, sizeof(modeset_cmds));
    assert(fb.width == 1280 && fb.height == 800);
    assert(!fb.blanked);
    dl165_fb_reset_dirty(&fb);

    /*
     * Simulate a `0xAF 0x6B` (WRITERLX16) command at byte offset 0x000000:
     *   total_pixels = 6
     *   raw_count    = 2 -> pixels [0xF800 (red), 0x07E0 (green)]
     *   repeat_count = 3 -> repeats 0x07E0 three MORE times (indices 2, 3, 4)
     *   raw_count    = 1 -> pixel  [0x001F (blue)] at index 5
     *
     * Feed it 1 byte at a time to prove split-URB streaming works cleanly!
     */
    const uint8_t rlx_cmd[] = {
        0xAF, 0x6B,
        0x00, 0x00, 0x00, /* addr = 0 */
        0x06,             /* total_pixels = 6 */
        0x02,             /* raw_count = 2 */
        0xF8, 0x00,       /* pixel 0: red   (BE16) */
        0x07, 0xE0,       /* pixel 1: green (BE16) */
        0x03,             /* repeat green 3 more times (pixels 2, 3, 4) */
        0x01,             /* raw_count = 1 */
        0x00, 0x1F,       /* pixel 5: blue  (BE16) */
        0xAF, 0xAF        /* trailing no-op pad bytes */
    };

    for (size_t i = 0; i < sizeof(rlx_cmd); i++) {
        dl165_proto_feed_bulk(&proto, &rlx_cmd[i], 1);
    }

    assert(fb.pixels[0] == 0xF800);
    assert(fb.pixels[1] == 0x07E0);
    assert(fb.pixels[2] == 0x07E0);
    assert(fb.pixels[3] == 0x07E0);
    assert(fb.pixels[4] == 0x07E0);
    assert(fb.pixels[5] == 0x001F);
    assert(fb.has_dirty);
    assert(fb.dirty_x1 == 0 && fb.dirty_y1 == 0 && fb.dirty_x2 == 6 && fb.dirty_y2 == 1);

    /* Also test `0xAF 0x6A` (WRITECOPY16) copying those 6 pixels to pixel offset 10 (byte 20). */
    const uint8_t copy_cmd[] = {
        0xAF, 0x6A,
        0x00, 0x00, 0x14, /* dst byte addr = 20 (pixel 10) */
        0x06,             /* count = 6 pixels */
        0x00, 0x00, 0x00  /* src byte addr = 0 */
    };
    dl165_proto_feed_bulk(&proto, copy_cmd, sizeof(copy_cmd));
    for (int i = 0; i < 6; i++) {
        assert(fb.pixels[10 + i] == fb.pixels[i]);
    }

    assert(proto.unknown_opcodes == 0);

    /* Verify BLANKMODE (0x1F) clears the framebuffer and marks it dirty. */
    dl165_fb_reset_dirty(&fb);
    const uint8_t blank_cmd[] = { 0xAF, 0x20, 0x1F, 0x01 };
    dl165_proto_feed_bulk(&proto, blank_cmd, sizeof(blank_cmd));
    assert(fb.blanked);
    assert(fb.has_dirty);
    assert(fb.pixels[0] == 0);

    dl165_fb_reset_dirty(&fb);
    const uint8_t unblank_cmd[] = { 0xAF, 0x20, 0x1F, 0x00 };
    dl165_proto_feed_bulk(&proto, unblank_cmd, sizeof(unblank_cmd));
    assert(!fb.blanked);
    assert(fb.has_dirty);

    dl165_proto_destroy(&proto);
    free(storage);
    printf("[PASS] test_modeset_and_rlx16 (modeset, split-byte RLX16, COPY16, blank/unblank)\n");
}

static void test_huffman_and_8bit_commands(void)
{
    const size_t cap = 1280U * 800U;
    uint16_t *storage = calloc(cap, sizeof(uint16_t));
    assert(storage != NULL);

    dl165_fb_t fb;
    dl165_fb_init(&fb, storage, cap, 1280, 800);

    dl165_proto_t proto;
    dl165_proto_init(&proto, &fb, 1280, 800, 60);

    /*
     * Build a 10-entry Huffman table (`0xAF 0xE0`):
     *   - Entry 0 (used by 8-bit 0x70): bit0 -> jump 0, bit1 -> jump 0
     *   - Entry 8 (16-bit start node):
     *       bit 0 -> delta +0x1000, jump 0 (emits accumulated pixel)
     *       bit 1 -> delta +0x0001, jump 9
     *   - Entry 9:
     *       bit 0 -> delta +0x0020, jump 0 (total +0x0021)
     *       bit 1 -> delta +0x07DF, jump 0 (total +0x07E0)
     */
    uint8_t table_cmd[2 + 8 + 10 * 9];
    memset(table_cmd, 0, sizeof(table_cmd));
    table_cmd[0] = 0xAF;
    table_cmd[1] = 0xE0;
    table_cmd[2] = 0x26; table_cmd[3] = 0x38; table_cmd[4] = 0x71; table_cmd[5] = 0xCD;
    table_cmd[6] = 0x00; table_cmd[7] = 0x00; /* padding */
    table_cmd[8] = 0x00; table_cmd[9] = 10;   /* entry_count = 10 (BE16) */

    /* Entry 8 starts at offset 10 + 8 * 9 = 82. */
    uint8_t *e8 = &table_cmd[10 + 8 * 9];
    e8[0] = 0x10; e8[1] = 0x00; /* colorA = 0x1000, jumpA = 0 */
    e8[4] = 0x09;               /* jumpA_lsb = 0, jumpB_lsb = 9 */
    e8[5] = 0x00; e8[6] = 0x01; /* colorB = 0x0001, jumpB = 9 */

    /* Entry 9 starts at offset 10 + 9 * 9 = 91. */
    uint8_t *e9 = &table_cmd[10 + 9 * 9];
    e9[0] = 0x00; e9[1] = 0x20; /* colorA = 0x0020, jumpA = 0 */
    e9[5] = 0x07; e9[6] = 0xDF; /* colorB = 0x07DF, jumpB = 0 */

    dl165_proto_feed_bulk(&proto, table_cmd, sizeof(table_cmd));
    assert(proto.huff_entry_count == 10);

    /*
     * Decode 3 pixels with `0xAF 0x78` at offset 0 (LSB-first bits):
     *   bit0 = 0         -> pixel 0 = 0x1000
     *   bit1 = 1, bit2=0 -> pixel 1 = 0x1000 + 0x0001 + 0x0020 = 0x1021
     *   bit3 = 1, bit4=1 -> pixel 2 = 0x1021 + 0x0001 + 0x07DF = 0x1801
     * Bits 0..4 = 0b11010 = 0x1A. Feed byte-by-byte to test split-URB parsing.
     */
    const uint8_t comp16_cmd[] = {
        0xAF, 0x78,
        0x00, 0x00, 0x00, /* addr = 0 */
        0x03,             /* 3 pixels */
        0x1A              /* LSB-first bitstream: 0, 1, 0, 1, 1 */
    };
    for (size_t i = 0; i < sizeof(comp16_cmd); i++) {
        dl165_proto_feed_bulk(&proto, &comp16_cmd[i], 1);
    }
    assert(fb.pixels[0] == 0x1000);
    assert(fb.pixels[1] == 0x1021);
    assert(fb.pixels[2] == 0x1801);

    /* Ensure 8-bit plane commands (0x60..0x63, 0x70) + trailing 0x00 keep sync. */
    const uint8_t mixed_8bit_and_raw16[] = {
        0xAF, 0x60, 0x00, 0x00, 0x00, 0x02, 0xAA, 0xBB,             /* RAW8 (2 px) */
        0xAF, 0x61, 0x00, 0x00, 0x00, 0x03, 0x03, 0xCC,             /* RL8 (3 px) */
        0xAF, 0x62, 0x00, 0x00, 0x00, 0x04, 0x00, 0x00, 0x08,       /* COPY8 */
        0xAF, 0x63, 0x00, 0x00, 0x00, 0x04, 0x02, 0x11, 0x22, 0x02, /* RLX8 */
        0xAF, 0x70, 0x00, 0x00, 0x00, 0x02, 0x00,                   /* COMP8 (2 px) */
        0xAF, 0x00,                                                 /* trailing zero pad */
        0xAF, 0x68, 0x00, 0x00, 0x08, 0x01, 0xF8, 0x1F              /* RAW16 pixel[4] = 0xF81F */
    };
    dl165_proto_feed_bulk(&proto, mixed_8bit_and_raw16, sizeof(mixed_8bit_and_raw16));
    assert(fb.pixels[4] == 0xF81F);
    assert(proto.unknown_opcodes == 0);

    dl165_proto_destroy(&proto);
    free(storage);
    printf("[PASS] test_huffman_and_8bit_commands (0xE0 table, 0x78 Huffman, 0x60..0x63+0x70 sync)\n");
}

static void test_windows_double_buffering(void)
{
    const size_t cap = 1280U * 800U;
    uint16_t *storage = calloc(cap, sizeof(uint16_t));
    assert(storage != NULL);

    dl165_fb_t fb;
    dl165_fb_init(&fb, storage, cap, 1280, 800);

    dl165_proto_t proto;
    dl165_proto_init(&proto, &fb, 1280, 800, 60);

    /* Configure Windows-style front buffer 0x306000, stride 2560 (1280*2). */
    const uint8_t init_regs[] = {
        0xAF, 0x20, 0x20, 0x30,
        0xAF, 0x20, 0x21, 0x60,
        0xAF, 0x20, 0x22, 0x00,
        0xAF, 0x20, 0x23, 0x00,
        0xAF, 0x20, 0x24, 0x0A,
        0xAF, 0x20, 0x25, 0x00,
        0xAF, 0x20, 0x1F, 0x00
    };
    dl165_proto_feed_bulk(&proto, init_regs, sizeof(init_regs));
    dl165_fb_reset_dirty(&fb);

    /* Write red pixel (0xF800) into BACK buffer 0xB06000; front buffer must stay 0! */
    const uint8_t draw_back[] = {
        0xAF, 0x68, 0xB0, 0x60, 0x00, 0x01, 0xF8, 0x00,
        /* Cross-offset COPY16 inside back buffer: 0xB06000 -> 0xB06002 */
        0xAF, 0x6A, 0xB0, 0x60, 0x02, 0x01, 0xB0, 0x60, 0x00
    };
    dl165_proto_feed_bulk(&proto, draw_back, sizeof(draw_back));
    assert(fb.pixels[0] == 0x0000);
    assert(fb.pixels[1] == 0x0000);
    assert(!fb.has_dirty);

    /* Flip active display base16 -> 0xB06000; front buffer must update atomically! */
    const uint8_t flip_to_back[] = {
        0xAF, 0x20, 0x20, 0xB0,
        0xAF, 0x20, 0x21, 0x60,
        0xAF, 0x20, 0x22, 0x00
    };
    dl165_proto_feed_bulk(&proto, flip_to_back, sizeof(flip_to_back));
    assert(fb.has_dirty);
    assert(fb.pixels[0] == 0xF800);
    assert(fb.pixels[1] == 0xF800);

    dl165_proto_destroy(&proto);
    free(storage);
    printf("[PASS] test_windows_double_buffering (0x306000 <-> 0xB06000 page flip + COPY16)\n");
}

static void test_portrait_edid_and_modeset(void)
{
    uint8_t edid[DL165_EDID_SIZE];
    assert(dl165_edid_generate(edid, 800, 1280, 60) == 0);
    assert(dl165_edid_validate(edid) == 1);

    /* Physical size is swapped for portrait (14cm x 22cm) and no 1024x768 fallback. */
    assert(edid[21] == 14 && edid[22] == 22);
    assert(edid[36] == 0x00);

    /* DTD #1 encodes 800x1280 and DTD #2 encodes 1200x1920. */
    uint16_t h1 = (uint16_t)(edid[56] | (((uint16_t)(edid[58] >> 4)) << 8));
    uint16_t v1 = (uint16_t)(edid[59] | (((uint16_t)(edid[61] >> 4)) << 8));
    uint16_t h2 = (uint16_t)(edid[74] | (((uint16_t)(edid[76] >> 4)) << 8));
    uint16_t v2 = (uint16_t)(edid[77] | (((uint16_t)(edid[79] >> 4)) << 8));
    assert(h1 == 800 && v1 == 1280);
    assert(h2 == 1200 && v2 == 1920);

    const size_t cap = (size_t)DL165_MAX_WIDTH * (size_t)DL165_MAX_HEIGHT;
    uint16_t *storage = calloc(cap, sizeof(uint16_t));
    assert(storage != NULL);

    dl165_fb_t fb;
    dl165_fb_init(&fb, storage, cap, 800, 1280);

    dl165_proto_t proto;
    dl165_proto_init(&proto, &fb, 800, 1280, 60);

    /* Verify vendor descriptor MaxWidth/MaxHeight allow 1920+ portrait modes. */
    uint8_t desc[64];
    int dn = dl165_proto_handle_ep0(&proto, 0x80, 0x06, 0x5F00, 0x0000, sizeof(desc),
                                    desc, sizeof(desc));
    assert(dn == DL165_VENDOR_DESC_SIZE);
    uint32_t max_w = (uint32_t)desc[15] | ((uint32_t)desc[16] << 8) |
                     ((uint32_t)desc[17] << 16) | ((uint32_t)desc[18] << 24);
    uint32_t max_h = (uint32_t)desc[22] | ((uint32_t)desc[23] << 8) |
                     ((uint32_t)desc[24] << 16) | ((uint32_t)desc[25] << 24);
    assert(max_w >= 1920U && max_h >= 1920U);

    /* Commit an 800x1280 modeset (0x0320 x 0x0500). */
    const uint8_t modeset[] = {
        0xAF, 0x20, 0xFF, 0xFF,
        0xAF, 0x20, 0x0F, 0x03,
        0xAF, 0x20, 0x10, 0x20,
        0xAF, 0x20, 0x17, 0x05,
        0xAF, 0x20, 0x18, 0x00,
        0xAF, 0x20, 0x1F, 0x00,
        0xAF, 0x20, 0xFF, 0x00
    };
    dl165_proto_feed_bulk(&proto, modeset, sizeof(modeset));
    assert(fb.width == 800 && fb.height == 1280);
    assert(!fb.blanked);

    /* Write cyan pixel (0x07FF) to bottom-right corner (x=799, y=1279). */
    const uint32_t corner_addr = (1279U * 800U + 799U) * 2U;
    const uint8_t corner_cmd[] = {
        0xAF, 0x68,
        (uint8_t)((corner_addr >> 16) & 0xFFU),
        (uint8_t)((corner_addr >> 8) & 0xFFU),
        (uint8_t)(corner_addr & 0xFFU),
        0x01,
        0x07, 0xFF
    };
    dl165_proto_feed_bulk(&proto, corner_cmd, sizeof(corner_cmd));
    assert(fb.pixels[1279U * 800U + 799U] == 0x07FFU);

    dl165_proto_destroy(&proto);
    free(storage);
    printf("[PASS] test_portrait_edid_and_modeset (800x1280@60, MaxH>=1920, bottom-right pixel)\n");
}

int main(void)
{
    test_edid_generation();
    test_ep0_control_requests();
    test_modeset_and_rlx16();
    test_huffman_and_8bit_commands();
    test_windows_double_buffering();
    test_portrait_edid_and_modeset();
    printf("All DL-165 protocol tests passed!\n");
    return 0;
}
