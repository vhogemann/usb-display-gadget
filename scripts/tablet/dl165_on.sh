#!/system/bin/sh
# dl165_on.sh — Switch the Fire HD 10 (suez) into USB DisplayLink DL-165 mode.
#
# Usage (run as root on the tablet, e.g. over Wi-Fi ADB):
#   sh /data/local/tmp/dl165_on.sh             # Safe test VID:PID 1d6b:0165
#   sh /data/local/tmp/dl165_on.sh --real-udl  # Real DisplayLink 17e9:02ee (requires kernel EP0 patch)
set -e

VID="1d6b"
PID="0165"
if [ "$1" = "--real-udl" ]; then
    VID="17e9"
    PID="02ee"
fi

ANDROID_USB="/sys/class/android_usb/android0"
FFS_DIR="/dev/usb-ffs/dl165"
DAEMON="/data/local/tmp/dl165d"
LOG="/data/local/tmp/dl165d.log"

echo "==> Keeping screen awake and launching DL-165 receiver app..."
svc power stayon usb
input keyevent KEYCODE_WAKEUP >/dev/null 2>&1 || true
wm dismiss-keyguard >/dev/null 2>&1 || true
am start -n com.firehd10.dl165/.MainActivity >/dev/null 2>&1 || true

echo "==> Stopping any previous dl165d instance..."
killall dl165d >/dev/null 2>&1 || true
echo 0 > "${ANDROID_USB}/enable"
sleep 0.3

echo "==> Mounting FunctionFS at ${FFS_DIR}..."
mkdir -p "${FFS_DIR}"
if ! mountpoint -q "${FFS_DIR}" 2>/dev/null; then
    mount -t functionfs dl165 "${FFS_DIR}"
fi

echo "==> Configuring android_usb gadget (${VID}:${PID})..."
echo "${VID}"           > "${ANDROID_USB}/idVendor"
echo "${PID}"           > "${ANDROID_USB}/idProduct"
echo "DisplayLink"      > "${ANDROID_USB}/iManufacturer"
echo "FireHD10-DL165"   > "${ANDROID_USB}/iProduct"
echo "ffs"              > "${ANDROID_USB}/functions"
echo "dl165"            > "${ANDROID_USB}/f_ffs/aliases" 2>/dev/null || true

echo "==> Starting dl165d (16 KB EP1 bulk buffer, local TCP bridge :5565)..."
nohup "${DAEMON}" \
    --ffs "${FFS_DIR}" \
    --udc-file "${ANDROID_USB}/enable" \
    --udc 1 \
    --tcp-port 5565 \
    </dev/null >"${LOG}" 2>&1 &

sleep 1.5
echo "==> Gadget state: $(cat "${ANDROID_USB}/state")"
cat "${LOG}"
