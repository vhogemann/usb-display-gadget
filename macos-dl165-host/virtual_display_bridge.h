/*
 * virtual_display_bridge.h — Minimal C wrapper around macOS CGVirtualDisplay.
 */

#ifndef DL165_VIRTUAL_DISPLAY_BRIDGE_H
#define DL165_VIRTUAL_DISPLAY_BRIDGE_H

#include <stdint.h>

typedef struct dl165_vdisplay dl165_vdisplay_t;

/*
 * Create a virtual macOS display backed by CoreGraphics CGVirtualDisplay.
 * Uses 1:1 native pixel resolution (hiDPI = 0) so USB 2.0 bandwidth matches
 * the panel resolution directly.
 * Returns an opaque handle on success, or NULL on failure.
 */
dl165_vdisplay_t *dl165_vdisplay_create(uint32_t width,
                                        uint32_t height,
                                        double refresh_hz,
                                        double width_mm,
                                        double height_mm,
                                        uint32_t vendor_id,
                                        uint32_t product_id,
                                        uint32_t serial,
                                        const char *name);

/* Return the CGDirectDisplayID for `vd`, or 0 if invalid. */
uint32_t dl165_vdisplay_get_id(const dl165_vdisplay_t *vd);

/* Tear down the virtual display and free `vd`. */
void dl165_vdisplay_destroy(dl165_vdisplay_t *vd);

#endif /* DL165_VIRTUAL_DISPLAY_BRIDGE_H */
