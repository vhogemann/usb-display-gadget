/*
 * edid.c — Builds a clean, standards-compliant 128-byte VESA EDID 1.3 block.
 *
 * EDID Byte Layout (128 bytes total):
 *   [0..7]     Fixed VESA header: 00 FF FF FF FF FF FF 00
 *   [8..17]    Manufacturer ID ("FHD"), product code, serial, manufacture date
 *   [18..19]   EDID version 1.3
 *   [20..24]   Basic display parameters (digital input, 22cm x 14cm, gamma 2.2)
 *   [25..34]   sRGB chromaticity coordinates
 *   [35..37]   Established timings (legacy safe modes like 1024x768@60)
 *   [38..53]   Standard timings (8 unused slots filled with 0x01 0x01)
 *   [54..71]   Detailed Timing Descriptor #1 (our preferred resolution!)
 *   [72..89]   Detailed Timing Descriptor #2 (secondary mode, e.g. 1920x1200@30)
 *   [90..107]  Monitor Range Limits descriptor (tells host min/max Hz & clock)
 *   [108..125] Monitor Name descriptor ("FireHD10-USB")
 *   [126]      Extension block count (0)
 *   [127]      Checksum byte (chosen so sum of bytes 0..127 mod 256 == 0)
 */

#include "edid.h"
#include <stdbool.h>
#include <string.h>

/*
 * Pack a single 18-byte VESA Detailed Timing Descriptor (DTD) using simple
 * reduced-blanking timings (CVT-RB style). Reduced blanking keeps the pixel
 * clock low, which is ideal for virtual/USB displays.
 */
static void write_dtd(uint8_t dtd[18],
                      uint16_t h_active,
                      uint16_t v_active,
                      uint8_t refresh_hz)
{
    /* Reduced blanking margins (standard VESA CVT-RB values). */
    const uint16_t h_blank = 160;
    const uint16_t h_front_porch = 48;
    const uint16_t h_sync_width = 32;

    const uint16_t v_blank = 35;
    const uint16_t v_front_porch = 3;
    const uint16_t v_sync_width = 6;

    const uint32_t h_total = (uint32_t)h_active + h_blank;
    const uint32_t v_total = (uint32_t)v_active + v_blank;

    /*
     * EDID stores pixel clock in units of 10 kHz (little-endian uint16).
     * Example: 1280x800@60 -> (1440 * 835 * 60) = 72.144 MHz -> 7214.
     */
    uint32_t pclk_10khz = (h_total * v_total * (uint32_t)refresh_hz) / 10000U;
    if (pclk_10khz > 0xFFFFU) {
        pclk_10khz = 0xFFFFU;
    }

    memset(dtd, 0, 18);

    /* Bytes 0..1: Pixel clock in 10 kHz steps (little-endian). */
    dtd[0] = (uint8_t)(pclk_10khz & 0xFFU);
    dtd[1] = (uint8_t)((pclk_10khz >> 8) & 0xFFU);

    /* Bytes 2..4: Horizontal active & blanking (lower 8 bits + upper 4+4 bits). */
    dtd[2] = (uint8_t)(h_active & 0xFFU);
    dtd[3] = (uint8_t)(h_blank & 0xFFU);
    dtd[4] = (uint8_t)((((h_active >> 8) & 0x0FU) << 4) | ((h_blank >> 8) & 0x0FU));

    /* Bytes 5..7: Vertical active & blanking (lower 8 bits + upper 4+4 bits). */
    dtd[5] = (uint8_t)(v_active & 0xFFU);
    dtd[6] = (uint8_t)(v_blank & 0xFFU);
    dtd[7] = (uint8_t)((((v_active >> 8) & 0x0FU) << 4) | ((v_blank >> 8) & 0x0FU));

    /* Bytes 8..11: Sync pulse offsets and widths. */
    dtd[8]  = (uint8_t)(h_front_porch & 0xFFU);
    dtd[9]  = (uint8_t)(h_sync_width & 0xFFU);
    dtd[10] = (uint8_t)(((v_front_porch & 0x0FU) << 4) | (v_sync_width & 0x0FU));
    dtd[11] = (uint8_t)((((h_front_porch >> 8) & 0x03U) << 6) |
                        (((h_sync_width  >> 8) & 0x03U) << 4) |
                        (((v_front_porch >> 4) & 0x03U) << 2) |
                        (((v_sync_width  >> 4) & 0x03U) << 0));

    /* Bytes 12..14: Physical image size in millimeters (~10.1" panel). */
    const bool portrait = (v_active > h_active);
    const uint16_t h_mm = portrait ? 136 : 217;
    const uint16_t v_mm = portrait ? 217 : 136;
    dtd[12] = (uint8_t)(h_mm & 0xFFU);
    dtd[13] = (uint8_t)(v_mm & 0xFFU);
    dtd[14] = (uint8_t)((((h_mm >> 8) & 0x0FU) << 4) | ((v_mm >> 8) & 0x0FU));

    /* Bytes 15..16: Borders = 0. */
    dtd[15] = 0;
    dtd[16] = 0;

    /* Byte 17: Non-interlaced, digital separate sync (+HSync, -VSync). */
    dtd[17] = 0x1AU;
}

int dl165_edid_generate(uint8_t out_edid[DL165_EDID_SIZE],
                        uint16_t width,
                        uint16_t height,
                        uint8_t refresh_hz)
{
    if (!out_edid || width < 320 || width > 2048 ||
        height < 240 || height > 2048 || refresh_hz < 24 || refresh_hz > 75) {
        return -1;
    }

    memset(out_edid, 0, DL165_EDID_SIZE);

    /* 1. Fixed 8-byte VESA EDID header. */
    static const uint8_t vesa_header[8] = {
        0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x00
    };
    memcpy(&out_edid[0], vesa_header, sizeof(vesa_header));

    /*
     * 2. Manufacturer ID ("FHD" packed into 3x 5-bit letters, big-endian):
     *    'F'=6, 'H'=8, 'D'=4 -> (6 << 10) | (8 << 5) | 4 = 0x1904
     */
    out_edid[8] = 0x19;
    out_edid[9] = 0x04;

    /* Product code: 0x0165 (little-endian). */
    out_edid[10] = 0x65;
    out_edid[11] = 0x01;

    /* Serial number: 1. */
    out_edid[12] = 0x01;

    /* Manufacture week 1, year 2026 (2026 - 1990 = 36). */
    out_edid[16] = 1;
    out_edid[17] = 36;

    /* 3. EDID structure version 1.3. */
    out_edid[18] = 1;
    out_edid[19] = 3;

    const bool portrait = (height > width);

    /* 4. Display parameters: digital input, physical size in cm, gamma 2.2, RGB color, preferred DTD. */
    out_edid[20] = 0x80;                 /* Digital input */
    out_edid[21] = portrait ? 14 : 22;   /* Width in cm */
    out_edid[22] = portrait ? 22 : 14;   /* Height in cm */
    out_edid[23] = 120;                  /* Gamma = (120 + 100) / 100 = 2.20 */
    out_edid[24] = 0x0A;                 /* RGB 4:4:4 + Preferred Timing Mode in DTD #1 */

    /* 5. Standard sRGB color chromaticity coordinates. */
    static const uint8_t srgb_chroma[10] = {
        0xEE, 0x91, 0xA3, 0x54, 0x4C, 0x99, 0x26, 0x0F, 0x50, 0x54
    };
    memcpy(&out_edid[25], srgb_chroma, sizeof(srgb_chroma));

    /*
     * 6. Established timings: allow 1024x768@60 as a safe universal fallback in
     *    landscape only (omit it in portrait so hosts don't fall back to landscape).
     */
    out_edid[35] = 0x00;
    out_edid[36] = portrait ? 0x00 : 0x08;
    out_edid[37] = 0x00;

    /* 7. Standard timings: fill all 8 slots with 0x01 0x01 ("unused"). */
    for (size_t i = 38; i < 54; i += 2) {
        out_edid[i]     = 0x01;
        out_edid[i + 1] = 0x01;
    }

    /* 8. Detailed Timing Descriptor #1: Preferred mode (e.g. 1280x800@60 or 800x1280@60). */
    write_dtd(&out_edid[54], width, height, refresh_hz);

    /* 9. Detailed Timing Descriptor #2: Secondary option matched to orientation. */
    if (portrait) {
        if (height < 1920) {
            write_dtd(&out_edid[72], 1200, 1920, 30);
        } else {
            write_dtd(&out_edid[72], 800, 1280, 60);
        }
    } else if (width < 1920) {
        write_dtd(&out_edid[72], 1920, 1080, 30);
    } else {
        write_dtd(&out_edid[72], 1280, 800, 60);
    }

    /* 10. Descriptor #3: Monitor Range Limits (24–75 Hz vertical, 24–90 kHz horiz, 200 MHz max). */
    uint8_t *range = &out_edid[90];
    range[3] = 0xFD; /* Tag: Display Range Limits */
    range[5] = 24;   /* Min V rate (Hz) */
    range[6] = 75;   /* Max V rate (Hz) */
    range[7] = 24;   /* Min H rate (kHz) */
    range[8] = 90;   /* Max H rate (kHz) */
    range[9] = 20;   /* Max pixel clock = 20 * 10 MHz = 200 MHz */
    range[10] = 0x00;
    range[11] = 0x0A;
    memset(&range[12], 0x20, 6);

    /* 11. Descriptor #4: Monitor Name ("FireHD10-USB"). */
    uint8_t *name = &out_edid[108];
    name[3] = 0xFC; /* Tag: Display Product Name */
    static const char label[] = "FireHD10-USB\n";
    memcpy(&name[5], label, sizeof(label) - 1);

    /* 12. No extension blocks, then compute the VESA checksum byte. */
    out_edid[126] = 0;

    uint32_t sum = 0;
    for (size_t i = 0; i < 127; i++) {
        sum += out_edid[i];
    }
    out_edid[127] = (uint8_t)((256U - (sum & 0xFFU)) & 0xFFU);

    return 0;
}

int dl165_edid_validate(const uint8_t edid[DL165_EDID_SIZE])
{
    static const uint8_t vesa_header[8] = {
        0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x00
    };

    if (!edid || memcmp(edid, vesa_header, sizeof(vesa_header)) != 0) {
        return 0;
    }

    uint32_t sum = 0;
    for (size_t i = 0; i < DL165_EDID_SIZE; i++) {
        sum += edid[i];
    }
    return (sum & 0xFFU) == 0;
}
