#!/system/bin/sh
# dl165_off.sh — Stop USB DisplayLink mode and restore normal USB ADB on Fire HD 10 (suez).
set -e

ANDROID_USB="/sys/class/android_usb/android0"

echo "==> Stopping dl165d..."
killall dl165d >/dev/null 2>&1 || true
sleep 0.3

echo "==> Disabling custom FunctionFS gadget..."
echo 0 > "${ANDROID_USB}/enable"
sleep 0.3

echo "==> Restoring stock Amazon Fire HD 10 USB ADB (1949:0288)..."
echo "adb"  > "${ANDROID_USB}/f_ffs/aliases" 2>/dev/null || true
echo "1949" > "${ANDROID_USB}/idVendor"
echo "0288" > "${ANDROID_USB}/idProduct"
setprop sys.usb.config none
sleep 0.3
setprop sys.usb.config adb

sleep 1
echo "==> Restored USB state: $(cat "${ANDROID_USB}/state") (functions=$(cat "${ANDROID_USB}/functions"))"
