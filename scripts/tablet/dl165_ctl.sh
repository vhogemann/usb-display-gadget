#!/system/bin/sh
# dl165_ctl.sh — Persistent USB mode switcher for Fire HD 10 (suez).
# Installed at /vendor/bin/dl165_ctl.sh and invoked by /vendor/bin/dl165_ctl_srv.
#
# Usage:
#   dl165_ctl.sh udl   # Switch to real plug-and-play DisplayLink DL-165 (17e9:02ee)
#   dl165_ctl.sh test  # Switch to safe test gadget (1d6b:0165) for dl165-host-sim
#   dl165_ctl.sh adb   # Stop dl165d and restore normal Amazon USB ADB (1949:0288)
set -e

MODE="${1:-status}"
ANDROID_USB="/sys/class/android_usb/android0"
FFS_DIR="/dev/usb-ffs/dl165"
DAEMON="/vendor/bin/dl165d"
LOG="/data/local/tmp/dl165d.log"

start_dl165() {
    VID="$1"
    PID="$2"

    killall dl165d >/dev/null 2>&1 || true

    # If USB-only adbd is holding the single android_usb ffs slot on a cold
    # boot (no Wi-Fi ADB tcp port set), stop USB adbd cleanly so FunctionFS
    # frees the gadget before dl165d binds.
    TCP_PORT="$(getprop service.adb.tcp.port 2>/dev/null || true)"
    if [ -z "${TCP_PORT}" ] || [ "${TCP_PORT}" = "-1" ]; then
        setprop sys.usb.config none
        sleep 0.3
    fi

    echo 0 > "${ANDROID_USB}/enable"
    sleep 0.25

    mkdir -p "${FFS_DIR}"
    if ! mountpoint -q "${FFS_DIR}" 2>/dev/null; then
        mount -t functionfs dl165 "${FFS_DIR}"
    fi

    echo "${VID}"         > "${ANDROID_USB}/idVendor"
    echo "${PID}"         > "${ANDROID_USB}/idProduct"
    echo "DisplayLink"    > "${ANDROID_USB}/iManufacturer"
    echo "FireHD10-DL165" > "${ANDROID_USB}/iProduct"
    echo "ffs"            > "${ANDROID_USB}/functions"
    echo "dl165"          > "${ANDROID_USB}/f_ffs/aliases" 2>/dev/null || true

    nohup "${DAEMON}" \
        --ffs "${FFS_DIR}" \
        --udc-file "${ANDROID_USB}/enable" \
        --udc 1 \
        --tcp-port 5565 \
        </dev/null >"${LOG}" 2>&1 &
    sleep 0.5
}

stop_dl165_restore_adb() {
    killall dl165d >/dev/null 2>&1 || true
    sleep 0.25
    echo 0 > "${ANDROID_USB}/enable"
    sleep 0.25

    echo "adb"  > "${ANDROID_USB}/f_ffs/aliases" 2>/dev/null || true
    echo "1949" > "${ANDROID_USB}/idVendor"
    echo "0288" > "${ANDROID_USB}/idProduct"
    setprop sys.usb.config none
    sleep 0.25
    setprop sys.usb.config adb
}

case "${MODE}" in
    udl)
        start_dl165 "17e9" "02ee"
        ;;
    test)
        start_dl165 "1d6b" "0165"
        ;;
    adb)
        stop_dl165_restore_adb
        ;;
    *)
        echo "Usage: $0 {udl|test|adb}" >&2
        exit 1
        ;;
esac
