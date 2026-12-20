#!/usr/bin/env bash
# setup_dummy_gadget.sh — Sets up a virtual DisplayLink DL-165 USB gadget
# on Fedora's built-in `dummy_hcd` USB loopback emulator.
#
# Usage:
#   sudo ./scripts/setup_dummy_gadget.sh            # Safe test VID:PID (1d6b:0165) for dl165-host-sim
#   sudo ./scripts/setup_dummy_gadget.sh --real-udl # DisplayLink VID:PID (17e9:02ee) for real udl.ko
#   sudo ./scripts/setup_dummy_gadget.sh --win-vm   # DisplayLink VID:PID (17e9:02ee) for Windows VM passthrough (no host udl.ko)
#   sudo ./scripts/setup_dummy_gadget.sh --gud      # GUD VID:PID (1d50:614d) for real mainline gud.ko
#   sudo ./scripts/setup_dummy_gadget.sh --gud-test # Safe GUD test VID:PID (1d6b:0166) for gud-host-sim
set -euo pipefail

GADGET_DIR="/sys/kernel/config/usb_gadget/dl165"
FFS_DIR="/dev/usb-ffs/dl165"

VID="0x1d6b"
PID="0x0165"
MANUF="DisplayLink"
PRODUCT="FireHD10-DL165"
LOAD_UDL=0
LOAD_GUD=0
GUD_MODE=0
WIN_VM=0
if [[ "${1:-}" == "--real-udl" ]]; then
  VID="0x17e9"
  PID="0x02ee"
  LOAD_UDL=1
elif [[ "${1:-}" == "--win-vm" ]]; then
  VID="0x17e9"
  PID="0x02ee"
  WIN_VM=1
elif [[ "${1:-}" == "--gud" ]]; then
  VID="0x1d50"
  PID="0x614d"
  MANUF="FireHD10"
  PRODUCT="FireHD10-GUD"
  LOAD_GUD=1
  GUD_MODE=1
elif [[ "${1:-}" == "--gud-test" ]]; then
  VID="0x1d6b"
  PID="0x0166"
  MANUF="FireHD10"
  PRODUCT="FireHD10-GUD-Test"
  GUD_MODE=1
fi

# 1. Load Fedora's built-in USB loopback emulator (`dummy_hcd`) and FunctionFS
if [[ "$WIN_VM" -eq 1 && -w /sys/bus/usb/drivers_autoprobe ]]; then
  # Ensure dummy_hcd's root hub binds to the kernel `hub` driver during probe.
  echo 1 > /sys/bus/usb/drivers_autoprobe
fi
modprobe libcomposite
modprobe usb_f_fs
modprobe dummy_hcd
if [[ "$LOAD_UDL" -eq 1 ]]; then
  modprobe udl
fi
if [[ "$LOAD_GUD" -eq 1 ]]; then
  modprobe gud
fi
if [[ "$WIN_VM" -eq 1 && -w /sys/bus/usb/drivers_autoprobe ]]; then
  # Pause host USB driver auto-binding so udl.ko does not grab 17e9:02ee before QEMU does.
  echo 0 > /sys/bus/usb/drivers_autoprobe
fi

# 2. Ensure configfs is mounted
mountpoint -q /sys/kernel/config || mount -t configfs none /sys/kernel/config

# 3. Clean up any leftover gadget cleanly before re-creating
if [[ -d "$GADGET_DIR" ]]; then
  "$(dirname "${BASH_SOURCE[0]}")/teardown_dummy_gadget.sh"
fi

# 4. Create the USB gadget descriptors
mkdir -p "$GADGET_DIR"
cd "$GADGET_DIR"

echo "$VID"  > idVendor
echo "$PID"  > idProduct
echo 0x0100  > bcdDevice  # v1.00
echo 0x0200  > bcdUSB     # USB 2.0 High Speed

mkdir -p strings/0x409
echo "FIREHD10DL165"   > strings/0x409/serialnumber
echo "$MANUF"          > strings/0x409/manufacturer
echo "$PRODUCT"        > strings/0x409/product

mkdir -p configs/c.1/strings/0x409
echo "DL-165 Config" > configs/c.1/strings/0x409/configuration
echo 250             > configs/c.1/MaxPower

mkdir -p functions/ffs.dl165
ln -sf functions/ffs.dl165 configs/c.1/ffs.dl165

# 5. Mount FunctionFS so `dl165d` can write USB descriptors to /dev/usb-ffs/dl165/ep0
mkdir -p "$FFS_DIR"
if ! mountpoint -q "$FFS_DIR"; then
  mount -t functionfs dl165 "$FFS_DIR"
fi

echo "Ready! FunctionFS mounted at $FFS_DIR (VID:PID = ${VID}:${PID})."
if [[ "$WIN_VM" -eq 1 ]]; then
  echo "1) Start verbose daemon: sudo ./build/dl165d --verbose --ffs $FFS_DIR --udc-file $GADGET_DIR/UDC --udc dummy_udc.0"
  echo "   (drivers_autoprobe is set to 0 so host udl.ko will not bind; QEMU can claim 17e9:02ee directly!)"
elif [[ "$GUD_MODE" -eq 1 ]]; then
  echo "1) Start GUD daemon:     sudo ./build/dl165d --proto gud --ffs $FFS_DIR --udc-file $GADGET_DIR/UDC --udc dummy_udc.0"
  if [[ "$LOAD_GUD" -eq 0 ]]; then
    echo "2) Start GUD simulator:  sudo ./build/gud-host-sim --lz4"
  fi
else
  echo "1) Start gadget daemon:  sudo ./build/dl165d --ffs $FFS_DIR --udc-file $GADGET_DIR/UDC --udc dummy_udc.0"
  if [[ "$LOAD_UDL" -eq 0 ]]; then
    echo "2) Start host simulator: sudo ./build/dl165-host-sim"
  fi
fi
echo "3) Start SDL2 preview:   ./scripts/dev-shell.sh core  ->  ./build/dl165-preview"
