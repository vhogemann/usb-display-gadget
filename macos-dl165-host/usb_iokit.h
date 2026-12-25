/*
 * usb_iokit.h — Native macOS IOKit USB hotplug watcher & bulk/EP0 transport.
 *
 * Zero external dependencies (no libusb, no Homebrew, no kexts). Uses
 * IOUSBDeviceInterface300 / IOUSBInterfaceInterface300 directly against the
 * Vendor-Specific interface (0xFF) exposed by DisplayLink DL-1x5 adapters and
 * our Fire HD 10 USB display gadget.
 */

#ifndef DL165_USB_IOKIT_H
#define DL165_USB_IOKIT_H

#include <stddef.h>
#include <stdint.h>

/* Identifying metadata reported on hotplug attach/detach. */
typedef struct {
    uint64_t entry_id;
    uint16_t vid;
    uint16_t pid;
    char     product_name[128];
} dl165_usb_info_t;

typedef struct dl165_usb_watcher dl165_usb_watcher_t;
typedef struct dl165_usb_device  dl165_usb_device_t;

typedef void (*dl165_usb_attach_cb_t)(const dl165_usb_info_t *info, void *ctx);
typedef void (*dl165_usb_detach_cb_t)(uint64_t entry_id, void *ctx);

/*
 * Start watching USB device attach/detach events on the main CFRunLoop.
 * Pass `vid_filter = 0` or `pid_filter = 0` to match any value.
 * Immediately delivers already-connected matching devices via `on_attach`.
 */
dl165_usb_watcher_t *dl165_usb_watcher_start(uint16_t vid_filter,
                                             uint16_t pid_filter,
                                             dl165_usb_attach_cb_t on_attach,
                                             dl165_usb_detach_cb_t on_detach,
                                             void *ctx);

/* Stop watching and release all IOKit notification resources. */
void dl165_usb_watcher_stop(dl165_usb_watcher_t *watcher);

/*
 * Open a USB device by its IORegistry `entry_id`, claim its Vendor-Specific
 * interface (0xFF), and locate the first Bulk OUT endpoint pipe.
 * Returns 0 on success, or -1 on error.
 */
int dl165_usb_open(uint64_t entry_id, dl165_usb_device_t **out_dev);

/* Release the claimed interface, close the device, and free `dev`. */
void dl165_usb_close(dl165_usb_device_t *dev);

/*
 * Perform DisplayLink DL-1x5 EP0 initialization:
 *   1. Optional vendor descriptor read (type 0x5F) for max pixel limit (non-fatal)
 *   2. Channel select / null encryption key handshake (bRequest 0x12)
 *   3. Read the 128-byte EDID byte-by-byte (bRequest 0x02, wIndex 0x00A1)
 * Returns 0 on success, or -1 if channel select or EDID read fails.
 */
int dl165_usb_handshake_and_edid(dl165_usb_device_t *dev,
                                 uint8_t edid_out[128],
                                 uint32_t *out_sku_pixels);

/*
 * Write `len` bytes to the Bulk OUT pipe in <= 32 KiB slices.
 * Returns 0 on success, or -1 on IOKit error/timeout.
 */
int dl165_usb_bulk_write(dl165_usb_device_t *dev,
                         const uint8_t *data,
                         size_t len,
                         uint32_t timeout_ms);

#endif /* DL165_USB_IOKIT_H */
