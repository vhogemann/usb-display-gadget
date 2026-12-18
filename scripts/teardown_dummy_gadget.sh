#!/usr/bin/env bash
# teardown_dummy_gadget.sh — Cleanly unbinds and removes the virtual DL-165 gadget.
set -euo pipefail

GADGET_DIR="/sys/kernel/config/usb_gadget/dl165"
FFS_DIR="/dev/usb-ffs/dl165"

if [[ -f "$GADGET_DIR/UDC" ]]; then
  echo "" > "$GADGET_DIR/UDC" 2>/dev/null || true
fi

if mountpoint -q "$FFS_DIR"; then
  umount "$FFS_DIR"
fi

if [[ -d "$GADGET_DIR" ]]; then
  rm -f "$GADGET_DIR/configs/c.1/ffs.dl165"
  rmdir "$GADGET_DIR/configs/c.1/strings/0x409" 2>/dev/null || true
  rmdir "$GADGET_DIR/configs/c.1" 2>/dev/null || true
  rmdir "$GADGET_DIR/functions/ffs.dl165" 2>/dev/null || true
  rmdir "$GADGET_DIR/strings/0x409" 2>/dev/null || true
  rmdir "$GADGET_DIR" 2>/dev/null || true
fi

echo "Virtual DL-165 gadget torn down cleanly."
