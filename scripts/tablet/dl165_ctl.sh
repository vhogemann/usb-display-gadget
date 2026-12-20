#!/system/bin/sh
# dl165_ctl.sh — Persistent USB mode switcher for Fire HD 10 (suez).
# Installed at /vendor/bin/dl165_ctl.sh and invoked by /vendor/bin/dl165_ctl_srv.
#
# Usage:
#   dl165_ctl.sh udl              # Switch to real plug-and-play DisplayLink DL-165 (17e9:02ee)
#   dl165_ctl.sh gud              # Switch to mainline Linux GUD display (1d50:614d)
#   dl165_ctl.sh test             # Switch to safe test gadget (1d6b:0165) for dl165-host-sim
#   dl165_ctl.sh adb              # Stop dl165d and restore normal Amazon USB ADB (1949:0288)
#   dl165_ctl.sh orient_landscape # Set 1280x800 landscape EDID (restarts daemon if active)
#   dl165_ctl.sh orient_portrait  # Set 800x1280 portrait EDID (restarts daemon if active)
set -e

MODE="${1:-status}"
ANDROID_USB="/sys/class/android_usb/android0"
FFS_DIR="/dev/usb-ffs/dl165"
DAEMON="/vendor/bin/dl165d"
LOG="/data/local/tmp/dl165d.log"
ORIENT_FILE="/data/local/tmp/dl165_orient"
RUN_ORIENT_FILE="/data/local/tmp/dl165_running_orient"

read_orient() {
    VAL="$(cat "${ORIENT_FILE}" 2>/dev/null || true)"
    if [ "${VAL}" = "portrait" ]; then
        echo "portrait"
    else
        echo "landscape"
    fi
}

current_usb_mode() {
    VID="$(cat "${ANDROID_USB}/idVendor" 2>/dev/null || true)"
    PID="$(cat "${ANDROID_USB}/idProduct" 2>/dev/null || true)"
    if [ "${VID}" = "17e9" ] && [ "${PID}" = "02ee" ]; then
        echo "udl"
    elif [ "${VID}" = "1d50" ] && [ "${PID}" = "614d" ]; then
        echo "gud"
    elif [ "${VID}" = "1d6b" ] && [ "${PID}" = "0165" ]; then
        echo "test"
    else
        echo "adb"
    fi
}

start_gadget() {
    VID="$1"
    PID="$2"
    PROTO="$3"
    MANUF="$4"
    PRODUCT="$5"
    ORIENT="$(read_orient)"
    if [ "${ORIENT}" = "portrait" ]; then
        W=800
        H=1280
    else
        W=1280
        H=800
    fi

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

    echo "${VID}"     > "${ANDROID_USB}/idVendor"
    echo "${PID}"     > "${ANDROID_USB}/idProduct"
    echo "${MANUF}"   > "${ANDROID_USB}/iManufacturer"
    echo "${PRODUCT}" > "${ANDROID_USB}/iProduct"
    echo "ffs"        > "${ANDROID_USB}/functions"
    echo "dl165"      > "${ANDROID_USB}/f_ffs/aliases" 2>/dev/null || true

    nohup "${DAEMON}" \
        --proto "${PROTO}" \
        --ffs "${FFS_DIR}" \
        --udc-file "${ANDROID_USB}/enable" \
        --udc 1 \
        --tcp-port 5565 \
        --width "${W}" \
        --height "${H}" \
        </dev/null >"${LOG}" 2>&1 &
    echo "${ORIENT}" > "${RUN_ORIENT_FILE}"
    sleep 0.5
}

stop_dl165_restore_adb() {
    killall dl165d >/dev/null 2>&1 || true
    rm -f "${RUN_ORIENT_FILE}"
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

apply_orientation() {
    TARGET="$1"
    echo "${TARGET}" > "${ORIENT_FILE}"
    CUR_MODE="$(current_usb_mode)"
    RUN_ORIENT="$(cat "${RUN_ORIENT_FILE}" 2>/dev/null || true)"
    if [ "${RUN_ORIENT}" = "${TARGET}" ]; then
        return 0
    fi
    case "${CUR_MODE}" in
        udl)
            start_gadget "17e9" "02ee" "dl165" "DisplayLink" "FireHD10-DL165"
            ;;
        gud)
            start_gadget "1d50" "614d" "gud" "FireHD10" "FireHD10-GUD"
            ;;
        test)
            start_gadget "1d6b" "0165" "dl165" "DisplayLink" "FireHD10-DL165"
            ;;
        *)
            # Never disturb USB ADB mode when orientation changes.
            return 0
            ;;
    esac
}

case "${MODE}" in
    udl)
        start_gadget "17e9" "02ee" "dl165" "DisplayLink" "FireHD10-DL165"
        ;;
    gud)
        start_gadget "1d50" "614d" "gud" "FireHD10" "FireHD10-GUD"
        ;;
    test)
        start_gadget "1d6b" "0165" "dl165" "DisplayLink" "FireHD10-DL165"
        ;;
    adb)
        stop_dl165_restore_adb
        ;;
    orient_landscape)
        apply_orientation "landscape"
        ;;
    orient_portrait)
        apply_orientation "portrait"
        ;;
    *)
        echo "Usage: $0 {udl|gud|test|adb|orient_landscape|orient_portrait}" >&2
        exit 1
        ;;
esac
