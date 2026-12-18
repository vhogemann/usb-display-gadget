#!/usr/bin/env python3
"""
repack_bootimg.py — Repack an Android v0 boot.img with a new Image.gz-dtb kernel.

Preserves the exact original header, load addresses, page size, OS version,
cmdline, and ramdisk from `boot_backup.img`, replacing only the kernel blob
and recomputing the exact AOSP v0 SHA-1 digest (`kernel + ksize + ramdisk +
rsize + second + ssize + dt_size(0)`).
"""

import hashlib
import os
import struct
import sys


def align(value: int, page_size: int) -> int:
    return ((value + page_size - 1) // page_size) * page_size


def main() -> int:
    if len(sys.argv) != 4:
        print(f"Usage: {sys.argv[0]} <boot_backup.img> <new_Image.gz-dtb> <boot_out.img>")
        return 1

    orig_path, kernel_path, out_path = sys.argv[1:4]
    orig = open(orig_path, "rb").read()
    new_kernel = open(kernel_path, "rb").read()

    magic, ksize, kaddr, rsize, raddr, ssize, saddr, tags, pagesize, unused, os_ver = (
        struct.unpack_from("<8s10I", orig, 0)
    )
    if magic != b"ANDROID!":
        raise SystemExit(f"ERROR: {orig_path} is not a valid ANDROID! boot image")
    if pagesize == 0 or (pagesize & (pagesize - 1)) != 0:
        raise SystemExit(f"ERROR: unexpected pagesize {pagesize}")
    if not new_kernel.startswith(b"\x1f\x8b\x08"):
        raise SystemExit(f"ERROR: {kernel_path} does not start with gzip magic (Image.gz-dtb expected)")
    if b"\xd0\x0d\xfe\xed" not in new_kernel:
        raise SystemExit(f"ERROR: {kernel_path} does not appear to contain an appended DTB")

    k_off = pagesize
    r_off = k_off + align(ksize, pagesize)
    s_off = r_off + align(rsize, pagesize)
    ramdisk = orig[r_off : r_off + rsize]
    second = orig[s_off : s_off + ssize]

    # Recompute exact AOSP mkbootimg v0 SHA-1 digest (including 4-byte dt_size=0).
    h = hashlib.sha1()
    h.update(new_kernel)
    h.update(struct.pack("<I", len(new_kernel)))
    h.update(ramdisk)
    h.update(struct.pack("<I", len(ramdisk)))
    h.update(second)
    h.update(struct.pack("<I", len(second)))
    h.update(struct.pack("<I", 0))  # dt_size = 0
    digest_field = h.digest() + b"\x00" * 12

    # Clone page 0 header verbatim, then patch kernel_size and SHA-1 id field.
    header = bytearray(orig[:pagesize])
    struct.pack_into("<I", header, 8, len(new_kernel))
    header[576:608] = digest_field

    def pad(blob: bytes) -> bytes:
        rem = len(blob) % pagesize
        return blob + (b"\x00" * (pagesize - rem) if rem else b"")

    out_bytes = bytes(header) + pad(new_kernel) + pad(ramdisk) + pad(second)

    max_boot_x = 16 * 1024 * 1024  # mmcblk0p11 = 16 MiB
    if len(out_bytes) > max_boot_x:
        raise SystemExit(f"ERROR: repacked boot image ({len(out_bytes)} B) exceeds 16 MiB boot_x!")

    with open(out_path, "wb") as f:
        f.write(out_bytes)

    print(f"Repacked {out_path} cleanly:")
    print(f"  Original kernel : {ksize:,} bytes")
    print(f"  New kernel      : {len(new_kernel):,} bytes")
    print(f"  Ramdisk         : {len(ramdisk):,} bytes (preserved verbatim)")
    print(f"  Total boot.img  : {len(out_bytes):,} bytes / {max_boot_x:,} bytes")
    print(f"  SHA-1 id        : {h.hexdigest()}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
