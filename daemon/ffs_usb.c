/*
 * ffs_usb.c — Linux USB FunctionFS descriptor registration & sysfs UDC helpers.
 */

#define _POSIX_C_SOURCE 200809L

#include "ffs_usb.h"

#include <errno.h>
#include <fcntl.h>
#include <linux/usb/ch9.h>
#include <linux/usb/functionfs.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

/*
 * FunctionFS v2 USB descriptors describing our single vendor-specific interface
 * with 1 Bulk OUT endpoint (EP 1 OUT, 64B Full-Speed / 512B High-Speed).
 *
 * Linux `udl` (`drivers/gpu/drm/udl/udl_main.c:247`) submits all pixel URBs
 * specifically to Bulk OUT endpoint #1 (`usb_sndbulkpipe(udev, 1)`).
 */
typedef struct {
    struct usb_interface_descriptor intf;
    struct usb_endpoint_descriptor_no_audio ep_out;
} __attribute__((packed)) dl165_intf_descs_t;

struct dl165_ffs_descs {
    struct usb_functionfs_descs_head_v2 header;
    uint32_t fs_count;
    uint32_t hs_count;
    dl165_intf_descs_t fs_descs;
    dl165_intf_descs_t hs_descs;
} __attribute__((packed));

static const struct dl165_ffs_descs g_ffs_descs = {
    .header = {
        .magic  = FFS_CPU_TO_LE32(FUNCTIONFS_DESCRIPTORS_MAGIC_V2),
        .length = FFS_CPU_TO_LE32(sizeof(struct dl165_ffs_descs)),
        /*
         * FUNCTIONFS_ALL_CTRL_RECIP is essential for DisplayLink `udl`:
         * Linux `udl` sends EDID reads (0xC0 / bRequest 0x02) and channel
         * select (0x40 / bRequest 0x12) with recipient = DEVICE (0x00),
         * not INTERFACE (0x01). Without this flag, composite.c stalls them
         * before they ever reach our ep0 loop!
         */
        .flags  = FFS_CPU_TO_LE32(FUNCTIONFS_HAS_FS_DESC |
                                  FUNCTIONFS_HAS_HS_DESC |
                                  FUNCTIONFS_ALL_CTRL_RECIP),
    },
    .fs_count = FFS_CPU_TO_LE32(2),
    .hs_count = FFS_CPU_TO_LE32(2),
    .fs_descs = {
        .intf = {
            .bLength            = sizeof(struct usb_interface_descriptor),
            .bDescriptorType    = USB_DT_INTERFACE,
            .bInterfaceNumber   = 0,
            .bAlternateSetting  = 0,
            .bNumEndpoints      = 1,
            .bInterfaceClass    = USB_CLASS_VENDOR_SPEC,
            .bInterfaceSubClass = 0x00,
            .bInterfaceProtocol = 0x00,
            .iInterface         = 1,
        },
        .ep_out = {
            .bLength          = sizeof(struct usb_endpoint_descriptor_no_audio),
            .bDescriptorType  = USB_DT_ENDPOINT,
            .bEndpointAddress = 1 | USB_DIR_OUT, /* EP 1 OUT */
            .bmAttributes     = USB_ENDPOINT_XFER_BULK,
            .wMaxPacketSize   = FFS_CPU_TO_LE16(64),
        },
    },
    .hs_descs = {
        .intf = {
            .bLength            = sizeof(struct usb_interface_descriptor),
            .bDescriptorType    = USB_DT_INTERFACE,
            .bInterfaceNumber   = 0,
            .bAlternateSetting  = 0,
            .bNumEndpoints      = 1,
            .bInterfaceClass    = USB_CLASS_VENDOR_SPEC,
            .bInterfaceSubClass = 0x00,
            .bInterfaceProtocol = 0x00,
            .iInterface         = 1,
        },
        .ep_out = {
            .bLength          = sizeof(struct usb_endpoint_descriptor_no_audio),
            .bDescriptorType  = USB_DT_ENDPOINT,
            .bEndpointAddress = 1 | USB_DIR_OUT, /* EP 1 OUT */
            .bmAttributes     = USB_ENDPOINT_XFER_BULK,
            .wMaxPacketSize   = FFS_CPU_TO_LE16(512),
        },
    },
};

/*
 * Legacy FunctionFS v1 descriptor header (used by older Android 3.x kernels
 * that don't understand FUNCTIONFS_DESCRIPTORS_MAGIC_V2).
 */
struct dl165_ffs_descs_v1 {
    uint32_t magic;
    uint32_t length;
    uint32_t fs_count;
    uint32_t hs_count;
    dl165_intf_descs_t fs_descs;
    dl165_intf_descs_t hs_descs;
} __attribute__((packed));

/* Human-readable USB interface string descriptors (English US, 0x0409). */
#define STR_INTF_DL165 "FireHD10 DL-165 Display"
struct dl165_ffs_strings {
    struct usb_functionfs_strings_head header;
    struct {
        uint16_t code;
        const char str1[sizeof(STR_INTF_DL165)];
    } __attribute__((packed)) lang0;
} __attribute__((packed));

static const struct dl165_ffs_strings g_dl165_ffs_strings = {
    .header = {
        .magic      = FFS_CPU_TO_LE32(FUNCTIONFS_STRINGS_MAGIC),
        .length     = FFS_CPU_TO_LE32(sizeof(struct dl165_ffs_strings)),
        .str_count  = FFS_CPU_TO_LE32(1),
        .lang_count = FFS_CPU_TO_LE32(1),
    },
    .lang0 = {
        .code = FFS_CPU_TO_LE16(0x0409),
        .str1 = STR_INTF_DL165,
    },
};

#define STR_INTF_GUD "FireHD10 GUD Display"
struct gud_ffs_strings {
    struct usb_functionfs_strings_head header;
    struct {
        uint16_t code;
        const char str1[sizeof(STR_INTF_GUD)];
    } __attribute__((packed)) lang0;
} __attribute__((packed));

static const struct gud_ffs_strings g_gud_ffs_strings = {
    .header = {
        .magic      = FFS_CPU_TO_LE32(FUNCTIONFS_STRINGS_MAGIC),
        .length     = FFS_CPU_TO_LE32(sizeof(struct gud_ffs_strings)),
        .str_count  = FFS_CPU_TO_LE32(1),
        .lang_count = FFS_CPU_TO_LE32(1),
    },
    .lang0 = {
        .code = FFS_CPU_TO_LE16(0x0409),
        .str1 = STR_INTF_GUD,
    },
};

int ffs_write_sysfs(const char *path, const char *value)
{
    int fd = open(path, O_WRONLY);
    if (fd < 0) {
        fprintf(stderr, "[dl165d] Failed to open %s: %s\n", path, strerror(errno));
        return -1;
    }
    size_t len = strlen(value);
    ssize_t w = write(fd, value, len);
    int saved_err = errno;
    close(fd);
    if (w < 0 || (size_t)w != len) {
        fprintf(stderr, "[dl165d] Failed to write '%s' to %s: %s\n",
                value, path, strerror(saved_err));
        return -1;
    }
    return 0;
}

int ffs_open_and_register(const char *ffs_dir, bool is_gud_mode,
                          int *out_ep0_fd, int *out_ep1_fd,
                          char *out_ep1_path, size_t ep1_path_cap)
{
    char ep0_path[256];
    snprintf(ep0_path, sizeof(ep0_path), "%s/ep0", ffs_dir);
    snprintf(out_ep1_path, ep1_path_cap, "%s/ep1", ffs_dir);

    int ep0_fd = open(ep0_path, O_RDWR);
    if (ep0_fd < 0) {
        fprintf(stderr, "[dl165d] Cannot open %s: %s\n", ep0_path, strerror(errno));
        fprintf(stderr, "[dl165d] Hint: run scripts/setup_dummy_gadget.sh first.\n");
        return -1;
    }

    /*
     * Write FunctionFS descriptors to ep0 with clean backward compatibility:
     *   - In DL-165 mode: try V2 + FUNCTIONFS_ALL_CTRL_RECIP first (needed
     *     for `udl.ko` device-recipient requests), then V2 FS+HS, then V1.
     *   - In GUD mode: all requests are standard `USB_RECIP_INTERFACE`, so
     *     use V2 FS+HS (no ALL_CTRL_RECIP) with legacy V1 fallback.
     */
    bool wrote_descs = false;
    if (!is_gud_mode) {
        if (write(ep0_fd, &g_ffs_descs, sizeof(g_ffs_descs)) == (ssize_t)sizeof(g_ffs_descs)) {
            wrote_descs = true;
        } else if (errno == EINVAL || errno == ENOSYS) {
            fprintf(stderr, "[dl165d] V2+ALL_CTRL_RECIP rejected (%s); trying V2 FS+HS...\n",
                    strerror(errno));
        } else {
            perror("[dl165d] write(ep0 descriptors)");
            close(ep0_fd);
            return -1;
        }
    }
    if (!wrote_descs) {
        struct dl165_ffs_descs v2_basic = g_ffs_descs;
        v2_basic.header.flags = FFS_CPU_TO_LE32(FUNCTIONFS_HAS_FS_DESC | FUNCTIONFS_HAS_HS_DESC);
        if (write(ep0_fd, &v2_basic, sizeof(v2_basic)) != (ssize_t)sizeof(v2_basic)) {
            struct dl165_ffs_descs_v1 v1 = {
                .magic    = FFS_CPU_TO_LE32(FUNCTIONFS_DESCRIPTORS_MAGIC),
                .length   = FFS_CPU_TO_LE32(sizeof(struct dl165_ffs_descs_v1)),
                .fs_count = g_ffs_descs.fs_count,
                .hs_count = g_ffs_descs.hs_count,
                .fs_descs = g_ffs_descs.fs_descs,
                .hs_descs = g_ffs_descs.hs_descs,
            };
            fprintf(stderr, "[dl165d] V2 FS+HS rejected (%s); trying legacy V1...\n",
                    strerror(errno));
            if (write(ep0_fd, &v1, sizeof(v1)) != (ssize_t)sizeof(v1)) {
                perror("[dl165d] write(ep0 v1 descriptors)");
                close(ep0_fd);
                return -1;
            }
        }
    }

    const void *strs = is_gud_mode ? (const void *)&g_gud_ffs_strings
                                   : (const void *)&g_dl165_ffs_strings;
    size_t strs_len = is_gud_mode ? sizeof(g_gud_ffs_strings)
                                  : sizeof(g_dl165_ffs_strings);
    if (write(ep0_fd, strs, strs_len) != (ssize_t)strs_len) {
        perror("[dl165d] write(ep0 strings)");
        close(ep0_fd);
        return -1;
    }
    fprintf(stderr, "[dl165d] Registered FunctionFS descriptors on %s (proto=%s)\n",
            ep0_path, is_gud_mode ? "gud" : "dl165");

    int ep1_fd = open(out_ep1_path, O_RDONLY);
    if (ep1_fd < 0) {
        fprintf(stderr, "[dl165d] Cannot open %s: %s\n", out_ep1_path, strerror(errno));
        close(ep0_fd);
        return -1;
    }

    *out_ep0_fd = ep0_fd;
    *out_ep1_fd = ep1_fd;
    return 0;
}

void ffs_reopen_ep1(int *ep1_fd, const char *ep1_path,
                    pthread_mutex_t *fd_lock,
                    const volatile sig_atomic_t *running)
{
    if (!ep1_path || (running && *running == 0)) {
        return;
    }
    pthread_mutex_lock(fd_lock);
    int old_fd = *ep1_fd;
    *ep1_fd = -1;
    pthread_mutex_unlock(fd_lock);
    if (old_fd >= 0) {
        close(old_fd);
    }

    int new_fd = open(ep1_path, O_RDONLY);
    if (new_fd < 0) {
        return;
    }
    if (running && *running == 0) {
        close(new_fd);
        return;
    }
    pthread_mutex_lock(fd_lock);
    *ep1_fd = new_fd;
    pthread_mutex_unlock(fd_lock);
}

void ffs_unbind_udc(const char *udc_file, const char *udc_name)
{
    if (!udc_file) {
        return;
    }
    /* Android's `android_usb/android0/enable` disables with "0"; configfs UDC uses "\n". */
    const char *unbind_val = (udc_name && strcmp(udc_name, "1") == 0) ? "0" : "\n";
    fprintf(stderr, "[dl165d] Unbinding UDC...\n");
    (void)ffs_write_sysfs(udc_file, unbind_val);
}
