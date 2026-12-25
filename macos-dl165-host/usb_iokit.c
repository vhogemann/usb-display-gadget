/*
 * usb_iokit.c — Native macOS IOKit USB hotplug watcher & bulk/EP0 transport.
 */

#include "usb_iokit.h"
#include "dl165_wire.h"

#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOCFPlugIn.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/usb/IOUSBLib.h>
#include <IOKit/usb/USB.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

struct dl165_usb_watcher {
    IONotificationPortRef notify_port;
    io_iterator_t         attach_iter;
    io_iterator_t         detach_iter;
    uint16_t              vid_filter;
    uint16_t              pid_filter;
    dl165_usb_attach_cb_t on_attach;
    dl165_usb_detach_cb_t on_detach;
    void                 *ctx;
};

struct dl165_usb_device {
    IOUSBDeviceInterface300    **dev;
    IOUSBInterfaceInterface300 **intf;
    UInt8                        bulk_out_pipe;
    bool                         dev_opened;
};

static uint16_t read_cf_u16_prop(io_service_t service, CFStringRef key)
{
    CFTypeRef ref = IORegistryEntryCreateCFProperty(service, key, kCFAllocatorDefault, 0);
    if (!ref) {
        return 0U;
    }
    int val = 0;
    if (CFGetTypeID(ref) == CFNumberGetTypeID()) {
        CFNumberGetValue((CFNumberRef)ref, kCFNumberIntType, &val);
    }
    CFRelease(ref);
    return (uint16_t)(val & 0xFFFF);
}

static void read_cf_string_prop(io_service_t service, CFStringRef key,
                                char *out, size_t cap, const char *fallback)
{
    if (cap == 0U) {
        return;
    }
    out[0] = '\0';

    CFTypeRef ref = IORegistryEntryCreateCFProperty(service, key, kCFAllocatorDefault, 0);
    if (ref) {
        if (CFGetTypeID(ref) == CFStringGetTypeID()) {
            CFStringGetCString((CFStringRef)ref, out, (CFIndex)cap, kCFStringEncodingUTF8);
        }
        CFRelease(ref);
    }

    if (out[0] == '\0' && fallback) {
        size_t len = strlen(fallback);
        if (len >= cap) {
            len = cap - 1U;
        }
        memcpy(out, fallback, len);
        out[len] = '\0';
    }
}

static CFMutableDictionaryRef make_usb_matching_dict(void)
{
    /*
     * On modern macOS, putting idVendor/idProduct at the top level of an
     * IOServiceMatching("IOUSBDevice") dict can match zero devices; match all
     * USB devices and filter VID/PID in handle_attach() instead.
     */
    return IOServiceMatching(kIOUSBDeviceClassName);
}

static void handle_attach(void *refcon, io_iterator_t iter)
{
    dl165_usb_watcher_t *w = (dl165_usb_watcher_t *)refcon;
    io_service_t service;
    while ((service = IOIteratorNext(iter)) != 0) {
        dl165_usb_info_t info;
        memset(&info, 0, sizeof(info));

        IORegistryEntryGetRegistryEntryID(service, &info.entry_id);
        info.vid = read_cf_u16_prop(service, CFSTR(kUSBVendorID));
        info.pid = read_cf_u16_prop(service, CFSTR(kUSBProductID));

        if ((w->vid_filter != 0U && info.vid != w->vid_filter) ||
            (w->pid_filter != 0U && info.pid != w->pid_filter)) {
            IOObjectRelease(service);
            continue;
        }

        read_cf_string_prop(service, CFSTR(kUSBProductString),
                            info.product_name, sizeof(info.product_name),
                            "DisplayLink USB");

        IOObjectRelease(service);

        if (w && w->on_attach) {
            w->on_attach(&info, w->ctx);
        }
    }
}

static void handle_detach(void *refcon, io_iterator_t iter)
{
    dl165_usb_watcher_t *w = (dl165_usb_watcher_t *)refcon;
    io_service_t service;
    while ((service = IOIteratorNext(iter)) != 0) {
        uint64_t entry_id = 0U;
        IORegistryEntryGetRegistryEntryID(service, &entry_id);
        IOObjectRelease(service);

        if (w && w->on_detach) {
            w->on_detach(entry_id, w->ctx);
        }
    }
}

dl165_usb_watcher_t *dl165_usb_watcher_start(uint16_t vid_filter,
                                             uint16_t pid_filter,
                                             dl165_usb_attach_cb_t on_attach,
                                             dl165_usb_detach_cb_t on_detach,
                                             void *ctx)
{
    dl165_usb_watcher_t *w = (dl165_usb_watcher_t *)calloc(1U, sizeof(*w));
    if (!w) {
        return NULL;
    }

    w->vid_filter = vid_filter;
    w->pid_filter = pid_filter;
    w->on_attach  = on_attach;
    w->on_detach  = on_detach;
    w->ctx        = ctx;

    w->notify_port = IONotificationPortCreate(kIOMainPortDefault);
    if (!w->notify_port) {
        free(w);
        return NULL;
    }

    CFRunLoopSourceRef rl_src = IONotificationPortGetRunLoopSource(w->notify_port);
    CFRunLoopAddSource(CFRunLoopGetMain(), rl_src, kCFRunLoopDefaultMode);

    /* Each IOServiceAddMatchingNotification call consumes one dict reference. */
    CFMutableDictionaryRef match_attach = make_usb_matching_dict();
    CFMutableDictionaryRef match_detach = make_usb_matching_dict();
    if (!match_attach || !match_detach) {
        if (match_attach) CFRelease(match_attach);
        if (match_detach) CFRelease(match_detach);
        dl165_usb_watcher_stop(w);
        return NULL;
    }

    kern_return_t kr_a = IOServiceAddMatchingNotification(
        w->notify_port, kIOMatchedNotification, match_attach,
        handle_attach, w, &w->attach_iter);
    kern_return_t kr_d = IOServiceAddMatchingNotification(
        w->notify_port, kIOTerminatedNotification, match_detach,
        handle_detach, w, &w->detach_iter);

    if (kr_a != KERN_SUCCESS || kr_d != KERN_SUCCESS) {
        dl165_usb_watcher_stop(w);
        return NULL;
    }

    /* Arm both iterators and deliver any devices already plugged in. */
    handle_detach(w, w->detach_iter);
    handle_attach(w, w->attach_iter);
    return w;
}

void dl165_usb_watcher_stop(dl165_usb_watcher_t *watcher)
{
    if (!watcher) {
        return;
    }
    if (watcher->attach_iter != 0) {
        IOObjectRelease(watcher->attach_iter);
    }
    if (watcher->detach_iter != 0) {
        IOObjectRelease(watcher->detach_iter);
    }
    if (watcher->notify_port) {
        IONotificationPortDestroy(watcher->notify_port);
    }
    free(watcher);
}

static io_service_t find_interface(IOUSBDeviceInterface300 **dev, bool vendor_only)
{
    IOUSBFindInterfaceRequest req;
    req.bInterfaceClass    = vendor_only ? 0xFFU : (UInt16)kIOUSBFindInterfaceDontCare;
    req.bInterfaceSubClass = (UInt16)kIOUSBFindInterfaceDontCare;
    req.bInterfaceProtocol = (UInt16)kIOUSBFindInterfaceDontCare;
    req.bAlternateSetting  = (UInt16)kIOUSBFindInterfaceDontCare;

    io_iterator_t iter = 0;
    kern_return_t kr = (*dev)->CreateInterfaceIterator(dev, &req, &iter);
    if (kr != kIOReturnSuccess || iter == 0) {
        return 0;
    }

    io_service_t intf = IOIteratorNext(iter);
    IOObjectRelease(iter);
    return intf;
}

int dl165_usb_open(uint64_t entry_id, dl165_usb_device_t **out_dev)
{
    if (!out_dev) {
        return -1;
    }
    *out_dev = NULL;

    CFMutableDictionaryRef matching = IORegistryEntryIDMatching(entry_id);
    if (!matching) {
        return -1;
    }

    io_service_t service = IOServiceGetMatchingService(kIOMainPortDefault, matching);
    if (service == 0) {
        return -1;
    }

    IOCFPlugInInterface **plugin = NULL;
    SInt32 score = 0;
    kern_return_t kr = IOCreatePlugInInterfaceForService(
        service, kIOUSBDeviceUserClientTypeID, kIOCFPlugInInterfaceID,
        &plugin, &score);
    IOObjectRelease(service);
    if (kr != kIOReturnSuccess || !plugin) {
        return -1;
    }

    IOUSBDeviceInterface300 **dev = NULL;
    HRESULT hr = (*plugin)->QueryInterface(
        plugin, CFUUIDGetUUIDBytes(kIOUSBDeviceInterfaceID300), (LPVOID *)&dev);
    (*plugin)->Release(plugin);
    if (hr != S_OK || !dev) {
        return -1;
    }

    /* Retry briefly if another probe still holds exclusive access during attach. */
    bool dev_opened = false;
    kr = kIOReturnError;
    for (int attempt = 0; attempt < 3; attempt++) {
        kr = (*dev)->USBDeviceOpen(dev);
        if (kr == kIOReturnSuccess) {
            dev_opened = true;
            break;
        }
        if (kr != kIOReturnExclusiveAccess) {
            break;
        }
        usleep(50000);
    }
    if (!dev_opened) {
        if (kr == kIOReturnExclusiveAccess) {
            /*
             * AppleUSBHostCompositeDevice or another user client may hold the
             * device handle while the Vendor-Specific interface (0xFF) remains
             * unclaimed; proceed directly to opening the interface and fall back
             * to ControlRequestTO() for EP0 transfers.
             */
            fprintf(stderr,
                    "[usb] USBDeviceOpen returned kIOReturnExclusiveAccess; "
                    "proceeding with interface-only access.\n");
        } else {
            fprintf(stderr, "[usb] USBDeviceOpen failed: 0x%08x\n", (unsigned)kr);
            (*dev)->Release(dev);
            return -1;
        }
    }

    /* Ensure configuration #1 is active when we own the device handle. */
    if (dev_opened) {
        UInt8 cur_cfg = 0U;
        if ((*dev)->GetConfiguration(dev, &cur_cfg) == kIOReturnSuccess && cur_cfg == 0U) {
            IOUSBConfigurationDescriptorPtr cfg_desc = NULL;
            if ((*dev)->GetConfigurationDescriptorPtr(dev, 0, &cfg_desc) == kIOReturnSuccess &&
                cfg_desc != NULL) {
                (*dev)->SetConfiguration(dev, cfg_desc->bConfigurationValue);
            }
        }
    }

    /* Prefer Vendor-Specific interface (0xFF); fall back to first interface. */
    io_service_t intf_svc = find_interface(dev, true);
    if (intf_svc == 0) {
        intf_svc = find_interface(dev, false);
    }
    if (intf_svc == 0) {
        fprintf(stderr, "[usb] No matching USB interface found.\n");
        if (dev_opened) (*dev)->USBDeviceClose(dev);
        (*dev)->Release(dev);
        return -1;
    }

    IOCFPlugInInterface **intf_plugin = NULL;
    kr = IOCreatePlugInInterfaceForService(
        intf_svc, kIOUSBInterfaceUserClientTypeID, kIOCFPlugInInterfaceID,
        &intf_plugin, &score);
    IOObjectRelease(intf_svc);
    if (kr != kIOReturnSuccess || !intf_plugin) {
        fprintf(stderr, "[usb] IOCreatePlugInInterfaceForService(intf) failed: 0x%08x\n",
                (unsigned)kr);
        if (dev_opened) (*dev)->USBDeviceClose(dev);
        (*dev)->Release(dev);
        return -1;
    }

    IOUSBInterfaceInterface300 **intf = NULL;
    hr = (*intf_plugin)->QueryInterface(
        intf_plugin, CFUUIDGetUUIDBytes(kIOUSBInterfaceInterfaceID300),
        (LPVOID *)&intf);
    (*intf_plugin)->Release(intf_plugin);
    if (hr != S_OK || !intf) {
        fprintf(stderr, "[usb] QueryInterface(IOUSBInterfaceInterface300) failed: 0x%08x\n",
                (unsigned)hr);
        if (dev_opened) (*dev)->USBDeviceClose(dev);
        (*dev)->Release(dev);
        return -1;
    }

    kr = (*intf)->USBInterfaceOpen(intf);
    if (kr != kIOReturnSuccess) {
        fprintf(stderr, "[usb] USBInterfaceOpen failed: 0x%08x\n", (unsigned)kr);
        (*intf)->Release(intf);
        if (dev_opened) (*dev)->USBDeviceClose(dev);
        (*dev)->Release(dev);
        return -1;
    }

    UInt8 num_ep = 0U;
    kr = (*intf)->GetNumEndpoints(intf, &num_ep);
    if (kr != kIOReturnSuccess) {
        fprintf(stderr, "[usb] GetNumEndpoints failed: 0x%08x\n", (unsigned)kr);
        (*intf)->USBInterfaceClose(intf);
        (*intf)->Release(intf);
        if (dev_opened) (*dev)->USBDeviceClose(dev);
        (*dev)->Release(dev);
        return -1;
    }

    UInt8 bulk_out_pipe = 0U;
    for (UInt8 pipe = 1U; pipe <= num_ep; pipe++) {
        UInt8 direction = 0U, number = 0U, xfer_type = 0U, interval = 0U;
        UInt16 max_pkt = 0U;
        if ((*intf)->GetPipeProperties(intf, pipe, &direction, &number,
                                       &xfer_type, &max_pkt, &interval) == kIOReturnSuccess) {
            if (direction == kUSBOut && xfer_type == kUSBBulk) {
                bulk_out_pipe = pipe;
                break;
            }
        }
    }

    if (bulk_out_pipe == 0U) {
        fprintf(stderr, "[usb] No Bulk OUT endpoint found (num_ep=%u).\n", (unsigned)num_ep);
        (*intf)->USBInterfaceClose(intf);
        (*intf)->Release(intf);
        if (dev_opened) (*dev)->USBDeviceClose(dev);
        (*dev)->Release(dev);
        return -1;
    }

    /* Reset host xHCI ring & gadget EP1 DATA0 toggle on open/wake (non-fatal). */
    kr = (*intf)->ClearPipeStallBothEnds(intf, bulk_out_pipe);
    if (kr != kIOReturnSuccess) {
        fprintf(stderr, "[usb] ClearPipeStallBothEnds(pipe %u) returned 0x%08x (continuing)\n",
                (unsigned)bulk_out_pipe, (unsigned)kr);
    }

    dl165_usb_device_t *handle = (dl165_usb_device_t *)calloc(1U, sizeof(*handle));
    if (!handle) {
        (*intf)->USBInterfaceClose(intf);
        (*intf)->Release(intf);
        if (dev_opened) (*dev)->USBDeviceClose(dev);
        (*dev)->Release(dev);
        return -1;
    }

    handle->dev           = dev;
    handle->intf          = intf;
    handle->bulk_out_pipe = bulk_out_pipe;
    handle->dev_opened    = dev_opened;
    *out_dev = handle;
    return 0;
}

void dl165_usb_close(dl165_usb_device_t *dev)
{
    if (!dev) {
        return;
    }
    if (dev->intf) {
        (*dev->intf)->USBInterfaceClose(dev->intf);
        (*dev->intf)->Release(dev->intf);
    }
    if (dev->dev) {
        if (dev->dev_opened) {
            (*dev->dev)->USBDeviceClose(dev->dev);
        }
        (*dev->dev)->Release(dev->dev);
    }
    free(dev);
}

static kern_return_t ep0_request(dl165_usb_device_t *dev, IOUSBDevRequestTO *req)
{
    if (dev->dev_opened && dev->dev) {
        kern_return_t kr = (*dev->dev)->DeviceRequestTO(dev->dev, req);
        if (kr != kIOReturnNotOpen) {
            return kr;
        }
    }
    if (dev->intf) {
        return (*dev->intf)->ControlRequestTO(dev->intf, 0U, req);
    }
    return kIOReturnNotOpen;
}

static uint32_t parse_vendor_desc_sku_pixels(const uint8_t *buf, size_t len)
{
    if (len < 4U || buf[1] != 0x5FU) {
        return 0U;
    }

    size_t pos = 2U;
    while (pos + 3U <= len) {
        uint16_t key = (uint16_t)((uint16_t)buf[pos] | ((uint16_t)buf[pos + 1U] << 8));
        uint8_t val_len = buf[pos + 2U];
        pos += 3U;
        if (pos + val_len > len) {
            break;
        }
        if (key == 0x0200U && val_len == 4U) {
            return (uint32_t)buf[pos] |
                   ((uint32_t)buf[pos + 1U] << 8) |
                   ((uint32_t)buf[pos + 2U] << 16) |
                   ((uint32_t)buf[pos + 3U] << 24);
        }
        pos += val_len;
    }
    return 0U;
}

int dl165_usb_handshake_and_edid(dl165_usb_device_t *dev,
                                 uint8_t edid_out[128],
                                 uint32_t *out_sku_pixels)
{
    if (!dev || !dev->dev || !edid_out) {
        return -1;
    }

    if (out_sku_pixels) {
        *out_sku_pixels = 0U;
    }

    /* 1. Optional vendor descriptor read (0x5F) for max pixel capability. */
    uint8_t vdesc[64];
    memset(vdesc, 0, sizeof(vdesc));
    IOUSBDevRequestTO req;
    memset(&req, 0, sizeof(req));
    req.bmRequestType     = 0x80U;
    req.bRequest          = 0x06U;
    req.wValue            = 0x5F00U;
    req.wIndex            = 0U;
    req.wLength           = sizeof(vdesc);
    req.pData             = vdesc;
    req.noDataTimeout     = 1000U;
    req.completionTimeout = 1000U;
    if (ep0_request(dev, &req) == kIOReturnSuccess &&
        out_sku_pixels && req.wLenDone > 2U) {
        *out_sku_pixels = parse_vendor_desc_sku_pixels(vdesc, req.wLenDone);
    }

    /* 2. DisplayLink standard null-key channel select (EP0 OUT 0x40 0x12). */
    uint8_t null_key[16] = {
        0x57U, 0xCDU, 0xDCU, 0xA7U, 0x1CU, 0x88U, 0x5EU, 0x15U,
        0x60U, 0xFEU, 0xC6U, 0x97U, 0x16U, 0x3DU, 0x47U, 0xF2U
    };
    memset(&req, 0, sizeof(req));
    req.bmRequestType     = 0x40U;
    req.bRequest          = 0x12U;
    req.wValue            = 0U;
    req.wIndex            = 0U;
    req.wLength           = sizeof(null_key);
    req.pData             = null_key;
    req.noDataTimeout     = 1000U;
    req.completionTimeout = 1000U;
    kern_return_t kr = ep0_request(dev, &req);
    if (kr != kIOReturnSuccess) {
        fprintf(stderr, "[usb] EP0 channel select (0x12) failed: 0x%08x\n", (unsigned)kr);
        return -1;
    }

    /* 3. Read 128-byte EDID one byte at a time (matching Linux udl). */
    for (uint16_t i = 0U; i < 128U; i++) {
        uint8_t reply[2] = { 0U, 0U };
        memset(&req, 0, sizeof(req));
        req.bmRequestType     = 0xC0U;
        req.bRequest          = 0x02U;
        req.wValue            = (UInt16)(i << 8);
        req.wIndex            = 0x00A1U;
        req.wLength           = 2U;
        req.pData             = reply;
        req.noDataTimeout     = 1000U;
        req.completionTimeout = 1000U;

        kr = ep0_request(dev, &req);
        if (kr != kIOReturnSuccess || req.wLenDone < 2U) {
            fprintf(stderr, "[usb] EP0 EDID read byte %u failed: 0x%08x (len=%u)\n",
                    (unsigned)i, (unsigned)kr, (unsigned)req.wLenDone);
            return -1;
        }
        edid_out[i] = reply[1];
    }

    return 0;
}

int dl165_usb_bulk_write(dl165_usb_device_t *dev,
                         const uint8_t *data,
                         size_t len,
                         uint32_t timeout_ms)
{
    if (!dev || !dev->intf || (!data && len > 0U)) {
        return -1;
    }

    size_t offset = 0U;
    while (offset < len) {
        size_t chunk = len - offset;
        if (chunk > DL165_WIRE_CHUNK_SIZE) {
            chunk = DL165_WIRE_CHUNK_SIZE;
        }

        kern_return_t kr = (*dev->intf)->WritePipeTO(
            dev->intf,
            dev->bulk_out_pipe,
            (void *)(data + offset),
            (UInt32)chunk,
            timeout_ms,
            timeout_ms);
        if (kr != kIOReturnSuccess) {
            fprintf(stderr, "[usb] WritePipeTO(pipe %u, %zu B) failed: 0x%08x\n",
                    (unsigned)dev->bulk_out_pipe, chunk, (unsigned)kr);
            if (kr == kIOUSBPipeStalled) {
                (void)(*dev->intf)->ClearPipeStallBothEnds(dev->intf, dev->bulk_out_pipe);
            }
            return -1;
        }
        offset += chunk;
    }

    return 0;
}
