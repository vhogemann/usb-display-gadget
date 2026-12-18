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

    /* 1. Vendor firmware descriptor (GET_DESCRIPTOR type 0x5F). */
    uint8_t buf[64];
    int n = dl165_proto_handle_ep0(&proto, 0x80, 0x06, 0x5F00, 0x0000, sizeof(buf),
                                   buf, sizeof(buf));
    assert(n == 13);
    assert(buf[0] == 13 && buf[1] == 0x5F && buf[2] == 0x01 && buf[4] == 11);

    /* 2. Standard channel select (Vendor OUT, bRequest 0x12). */
    assert(!proto.channel_selected);
    assert(dl165_proto_handle_ep0(&proto, 0x40, 0x12, 0, 0, 16, buf, sizeof(buf)) == 0);
    assert(proto.channel_selected);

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

    free(storage);
    printf("[PASS] test_ep0_control_requests (vendor desc, channel 0x12, EDID)\n");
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

    free(storage);
    printf("[PASS] test_modeset_and_rlx16 (modeset, split-byte RLX16, COPY16, blank/unblank)\n");
}

int main(void)
{
    test_edid_generation();
    test_ep0_control_requests();
    test_modeset_and_rlx16();
    printf("All DL-165 protocol tests passed!\n");
    return 0;
}
