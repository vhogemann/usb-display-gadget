/*
 * edid.h — VESA EDID 1.3 generator for our emulated DisplayLink monitor.
 *
 * When a host PC (Linux `udl` or Windows) plugs in a DisplayLink adapter,
 * it asks the adapter for a 128-byte EDID ("Extended Display Identification
 * Data") block. That block tells the host:
 *   - What this monitor is called ("FireHD10-USB")
 *   - Its physical dimensions in centimeters (roughly 10.1" 16:10)
 *   - Which screen resolutions and refresh rates it supports
 */

#ifndef DL165_EDID_H
#define DL165_EDID_H

#include <stdint.h>
#include <stddef.h>

/* Standard VESA base EDID block is always exactly 128 bytes. */
#define DL165_EDID_SIZE 128

/*
 * Build a valid 128-byte EDID 1.3 block in `out_edid`.
 *
 * Preferred (first) mode is `width x height @ refresh_hz` (e.g. 1280x800@60).
 * We also include a fallback standard mode (1024x768) and monitor name string.
 * Returns 0 on success, or -1 if arguments are invalid.
 */
int dl165_edid_generate(uint8_t out_edid[DL165_EDID_SIZE],
                        uint16_t width,
                        uint16_t height,
                        uint8_t refresh_hz);

/*
 * Verify that an EDID block has the valid 8-byte VESA header and that the
 * sum of all 128 bytes modulo 256 equals 0 (required by VESA EDID spec).
 * Returns 1 if valid, 0 otherwise.
 */
int dl165_edid_validate(const uint8_t edid[DL165_EDID_SIZE]);

#endif /* DL165_EDID_H */
