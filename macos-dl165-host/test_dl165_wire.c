/*
 * test_dl165_wire.c — Round-trip unit tests for dl165_wire.c against core/.
 */

#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "dl165_wire.h"
#include "dl165_proto.h"
#include "edid.h"
#include "framebuffer.h"

static uint16_t pack_rgb565_from_bgra(uint8_t b, uint8_t g, uint8_t r)
{
    return (uint16_t)(((uint16_t)(r >> 3) << 11) |
                      ((uint16_t)(g >> 2) << 5) |
                      (uint16_t)(b >> 3));
}

static void put_bgra(uint8_t *buf, size_t stride, uint32_t x, uint32_t y,
                     uint8_t r, uint8_t g, uint8_t b)
{
    uint8_t *p = buf + (size_t)y * stride + (size_t)x * 4U;
    p[0] = b;
    p[1] = g;
    p[2] = r;
    p[3] = 0xFFU;
}

static int feed_proto_cb(const uint8_t *data, size_t len, void *ctx)
{
    assert(len > 0U);
    assert(len <= DL165_WIRE_CHUNK_SIZE);
    dl165_proto_t *proto = (dl165_proto_t *)ctx;
    dl165_proto_feed_bulk(proto, data, len);
    return 0;
}

static void test_lfsr16(void)
{
    assert(dl165_lfsr16(0U) == 0xFFFFU);
    assert(dl165_lfsr16(1U) == 0xFFFEU);
    assert(dl165_lfsr16(65535U) == 0xFFFFU);
    printf("[PASS] test_lfsr16\n");
}

static void test_edid_roundtrip(void)
{
    uint8_t edid[DL165_EDID_SIZE];
    dl165_mode_t mode;

    /* Landscape 1280x800@60 */
    assert(dl165_edid_generate(edid, 1280U, 800U, 60U) == 0);
    assert(dl165_edid_parse_mode(edid, &mode) == 0);
    assert(mode.width == 1280U);
    assert(mode.height == 800U);
    assert(mode.refresh_hz == 60U);
    assert(mode.htotal == 1440U);
    assert(mode.vtotal == 835U);
    assert(mode.width_mm == 217U);
    assert(mode.height_mm == 136U);
    assert(strcmp(mode.monitor_name, "FireHD10-USB") == 0);

    /* Portrait 800x1280@60 */
    assert(dl165_edid_generate(edid, 800U, 1280U, 60U) == 0);
    assert(dl165_edid_parse_mode(edid, &mode) == 0);
    assert(mode.width == 800U);
    assert(mode.height == 1280U);
    assert(mode.refresh_hz == 60U);
    assert(mode.width_mm == 136U);
    assert(mode.height_mm == 217U);
    assert(strcmp(mode.monitor_name, "FireHD10-USB") == 0);

    /* Corrupt checksum must fail */
    edid[127] ^= 0x5AU;
    assert(dl165_edid_parse_mode(edid, &mode) == -1);

    /* Fallback mode sanity */
    dl165_mode_make_fallback(1280U, 800U, 60U, &mode);
    assert(mode.width == 1280U);
    assert(mode.height == 800U);
    assert(mode.refresh_hz == 60U);
    assert(mode.clock_khz == 72144U);
    assert(mode.htotal == 1440U);
    assert(mode.vtotal == 835U);
    printf("[PASS] test_edid_roundtrip\n");
}

static void assert_fb_matches_bgra(const dl165_fb_t *fb, const uint8_t *bgra,
                                   uint32_t w, uint32_t h, size_t stride)
{
    for (uint32_t y = 0U; y < h; y++) {
        for (uint32_t x = 0U; x < w; x++) {
            const uint8_t *p = bgra + (size_t)y * stride + (size_t)x * 4U;
            uint16_t expected = pack_rgb565_from_bgra(p[0], p[1], p[2]);
            uint16_t actual = fb->pixels[y * w + x];
            if (actual != expected) {
                fprintf(stderr,
                        "Pixel mismatch at (%u,%u): got 0x%04X expected 0x%04X\n",
                        x, y, actual, expected);
                abort();
            }
        }
    }
}

static void test_modeset_and_frame_roundtrip(void)
{
    /* Verify 1280x800 modeset packet fits and decodes cleanly. */
    const uint32_t hd_w = 1280U, hd_h = 800U;
    uint16_t *hd_storage = (uint16_t *)calloc((size_t)hd_w * hd_h, sizeof(uint16_t));
    assert(hd_storage != NULL);
    dl165_fb_t hd_fb;
    dl165_proto_t hd_proto;
    dl165_fb_init(&hd_fb, hd_storage, (size_t)hd_w * hd_h, hd_w, hd_h);
    dl165_proto_init(&hd_proto, &hd_fb, (uint16_t)hd_w, (uint16_t)hd_h, 60U);

    dl165_mode_t hd_mode;
    dl165_mode_make_fallback((uint16_t)hd_w, (uint16_t)hd_h, 60U, &hd_mode);
    uint8_t ms_buf[DL165_WIRE_MAX_MODESET_BYTES];
    size_t ms_len = dl165_wire_build_modeset(&hd_mode, ms_buf, sizeof(ms_buf));
    assert(ms_len > 0U && ms_len <= sizeof(ms_buf));
    dl165_proto_feed_bulk(&hd_proto, ms_buf, ms_len);
    assert(hd_fb.width == hd_w);
    assert(hd_fb.height == hd_h);
    assert(!hd_fb.blanked);
    assert(hd_proto.unknown_opcodes == 0U);
    dl165_proto_destroy(&hd_proto);
    free(hd_storage);

    /* Full pixel-exact round-trip on 320x240. */
    const uint32_t w = 320U, h = 240U;
    const size_t stride = (size_t)w * 4U;
    uint16_t *storage = (uint16_t *)calloc((size_t)w * h, sizeof(uint16_t));
    uint8_t *bgra = (uint8_t *)calloc((size_t)h * stride, 1U);
    assert(storage != NULL && bgra != NULL);

    dl165_fb_t fb;
    dl165_proto_t proto;
    dl165_fb_init(&fb, storage, (size_t)w * h, 640U, 480U);
    dl165_proto_init(&proto, &fb, (uint16_t)w, (uint16_t)h, 60U);

    dl165_mode_t mode;
    dl165_mode_make_fallback((uint16_t)w, (uint16_t)h, 60U, &mode);
    ms_len = dl165_wire_build_modeset(&mode, ms_buf, sizeof(ms_buf));
    assert(ms_len > 0U);
    dl165_proto_feed_bulk(&proto, ms_buf, ms_len);
    assert(fb.width == w && fb.height == h && !fb.blanked);
    assert(proto.unknown_opcodes == 0U);

    /* Build synthetic test patterns covering raw runs, RLE runs, and 256-px count==0. */
    for (uint32_t y = 0U; y < h; y++) {
        for (uint32_t x = 0U; x < w; x++) {
            if (y < 40U) {
                /* Full-width solid color (exercises repeat_count=255 and count=256->0). */
                put_bgra(bgra, stride, x, y, 0x20U, 0x80U, 0xE0U);
            } else if (y < 80U) {
                /* All-distinct horizontal gradient (exercises raw_count=256->0). */
                put_bgra(bgra, stride, x, y, (uint8_t)(x * 3U), (uint8_t)(y * 5U), (uint8_t)(255U - x));
            } else if (y < 140U) {
                /* Solid color bars. */
                uint32_t bar = x / 40U;
                put_bgra(bgra, stride, x, y,
                         (bar & 1U) ? 0xFFU : 0x00U,
                         (bar & 2U) ? 0xFFU : 0x00U,
                         (bar & 4U) ? 0xFFU : 0x00U);
            } else if (y < 200U) {
                /* Alternating short runs and singletons. */
                if ((x % 17U) < 5U) {
                    put_bgra(bgra, stride, x, y, 0xF8U, 0x40U, 0x20U);
                } else {
                    put_bgra(bgra, stride, x, y, (uint8_t)(x ^ y), (uint8_t)(x + y), (uint8_t)(y * 2U));
                }
            } else {
                /* Exact 256-pixel distinct run followed by 64-pixel repeat. */
                if (x < 256U) {
                    put_bgra(bgra, stride, x, y, (uint8_t)x, (uint8_t)(255U - x), (uint8_t)((x * 7U) & 0xFFU));
                } else {
                    put_bgra(bgra, stride, x, y, 0x10U, 0xF0U, 0x30U);
                }
            }
        }
    }

    dl165_encoder_t enc;
    assert(dl165_encoder_init(&enc, w, h) == 0);

    size_t sent = 0U;
    assert(dl165_encoder_encode_bgra(&enc, bgra, stride, NULL, 0U,
                                     feed_proto_cb, &proto, &sent) == 0);
    assert(sent > 0U);
    assert(proto.unknown_opcodes == 0U);
    assert_fb_matches_bgra(&fb, bgra, w, h, stride);

    /* Identical frame must transmit 0 bytes. */
    size_t noop_sent = 999U;
    assert(dl165_encoder_encode_bgra(&enc, bgra, stride, NULL, 0U,
                                     feed_proto_cb, &proto, &noop_sent) == 0);
    assert(noop_sent == 0U);

    /* Dirty 40x30 rect update at (100, 80). */
    for (uint32_t y = 80U; y < 110U; y++) {
        for (uint32_t x = 100U; x < 140U; x++) {
            put_bgra(bgra, stride, x, y, 0xA0U, 0x30U, 0xD8U);
        }
    }
    dl165_rect_t dirty = { 100U, 80U, 40U, 30U };
    size_t dirty_sent = 0U;
    assert(dl165_encoder_encode_bgra(&enc, bgra, stride, &dirty, 1U,
                                     feed_proto_cb, &proto, &dirty_sent) == 0);
    assert(dirty_sent > 0U && dirty_sent < 4096U);
    assert(proto.unknown_opcodes == 0U);
    assert_fb_matches_bgra(&fb, bgra, w, h, stride);

    /* Blank / unblank commands. */
    uint8_t blank_buf[DL165_WIRE_MAX_BLANK_BYTES];
    size_t blank_len = dl165_wire_build_blank(true, blank_buf, sizeof(blank_buf));
    assert(blank_len == 13U);
    dl165_proto_feed_bulk(&proto, blank_buf, blank_len);
    assert(fb.blanked == true);

    blank_len = dl165_wire_build_blank(false, blank_buf, sizeof(blank_buf));
    assert(blank_len == 13U);
    dl165_proto_feed_bulk(&proto, blank_buf, blank_len);
    assert(fb.blanked == false);

    /* Invalidate forces full retransmit even on unchanged pixels. */
    dl165_encoder_invalidate(&enc);
    size_t full_sent = 0U;
    assert(dl165_encoder_encode_bgra(&enc, bgra, stride, &dirty, 1U,
                                     feed_proto_cb, &proto, &full_sent) == 0);
    assert(full_sent == sent || full_sent > dirty_sent);
    assert_fb_matches_bgra(&fb, bgra, w, h, stride);

    dl165_encoder_destroy(&enc);
    dl165_proto_destroy(&proto);
    free(bgra);
    free(storage);

    printf("[PASS] test_modeset_and_frame_roundtrip (full=%zu B, dirty=%zu B)\n",
           sent, dirty_sent);
}

int main(void)
{
    test_lfsr16();
    test_edid_roundtrip();
    test_modeset_and_frame_roundtrip();
    printf("All dl165_wire tests passed.\n");
    return 0;
}
