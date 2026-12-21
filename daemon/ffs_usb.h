/*
 * ffs_usb.h — Linux USB FunctionFS descriptor registration & sysfs UDC helpers.
 *
 * Isolates all FunctionFS descriptor versioning (V2+ALL_CTRL_RECIP -> V2 FS+HS
 * -> legacy V1), string descriptors, sysfs UDC bind/unbind, and sticky-error
 * EP1 reopening from the display protocol logic.
 */

#ifndef DAEMON_FFS_USB_H
#define DAEMON_FFS_USB_H

#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/*
 * 32 KB EP1 bulk read chunk: exact multiple of 512 B High-Speed packet size,
 * safely inside MediaTek MT8173 QMU's 16-bit (65,535 B) GPD length field and
 * halves syscall/interrupt overhead vs 16 KB on full-screen frames.
 */
#define DL165_EP1_CHUNK_SIZE 32768U

/* Little-endian conversion macros for USB wire fields. */
#if __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
#define FFS_CPU_TO_LE16(x) ((uint16_t)(x))
#define FFS_CPU_TO_LE32(x) ((uint32_t)(x))
#else
#define FFS_CPU_TO_LE16(x) __builtin_bswap16((uint16_t)(x))
#define FFS_CPU_TO_LE32(x) __builtin_bswap32((uint32_t)(x))
#endif

/* Write a string to a sysfs/configfs file (e.g. binding/unbinding UDC). */
int ffs_write_sysfs(const char *path, const char *value);

/*
 * Open `<ffs_dir>/ep0`, register USB FunctionFS descriptors and strings
 * (with automatic V2+ALL_CTRL_RECIP -> V2 FS+HS -> V1 fallback), and open
 * `<ffs_dir>/ep1` created by the kernel.
 * Returns 0 on success, -1 on error.
 */
int ffs_open_and_register(const char *ffs_dir, bool is_gud_mode,
                          int *out_ep0_fd, int *out_ep1_fd,
                          char *out_ep1_path, size_t ep1_path_cap);

/*
 * Reopen `ep1` after ESHUTDOWN/ENODEV so FunctionFS clears any sticky
 * `epfile->error` flag left behind by a USB suspend or unplug (stops kernel
 * `ffs_epfile_io` ratelimit spam on legacy Android 3.18 kernels).
 */
void ffs_reopen_ep1(int *ep1_fd, const char *ep1_path,
                    pthread_mutex_t *fd_lock,
                    const volatile sig_atomic_t *running);

/* Unbind the gadget from `udc_file` (handles both configfs and android_usb). */
void ffs_unbind_udc(const char *udc_file, const char *udc_name);

#endif /* DAEMON_FFS_USB_H */
