#!/system/bin/sh
# dl165_ctl.sh — Universal USB display mode switcher for rooted Android.
# Auto-detects modern ConfigFS USB gadgets (/config/usb_gadget/g1, Android 4.14+)
# and falls back to legacy android_usb (/sys/class/android_usb/android0, 3.18/4.4).
#
# Usage:
#   dl165_ctl.sh udl              # DisplayLink DL-165 (17e9:02ee)
#   dl165_ctl.sh gud              # Mainline Linux GUD (1d50:614d)
#   dl165_ctl.sh test             # Safe test gadget (1d6b:0165) for dl165-host-sim
#   dl165_ctl.sh adb              # Stop dl165d and restore stock USB ADB
#   dl165_ctl.sh orient_landscape # Set landscape EDID (restarts daemon if active)
#   dl165_ctl.sh orient_portrait  # Set portrait EDID (restarts daemon if active)
#   dl165_ctl.sh res_1280x800     # Set 1280x800 preferred resolution
#   dl165_ctl.sh res_1600x900     # Set 1600x900 preferred resolution
#   dl165_ctl.sh res_1920x1080    # Set 1920x1080 preferred resolution
#   dl165_ctl.sh res_1920x1200    # Set 1920x1200 preferred resolution
set -e

MODE="${1:-status}"
SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
if [ -x "${SCRIPT_DIR}/dl165d" ]; then
    DAEMON="${SCRIPT_DIR}/dl165d"
else
    DAEMON="/vendor/bin/dl165d"
fi

FFS_DIR="/dev/usb-ffs/dl165"
LOG="/data/local/tmp/dl165d.log"
ORIENT_FILE="/data/local/tmp/dl165_orient"
RUN_ORIENT_FILE="/data/local/tmp/dl165_running_orient"
RES_FILE="/data/local/tmp/dl165_res"
RUN_RES_FILE="/data/local/tmp/dl165_running_res"
ORIG_VID_FILE="/data/local/tmp/dl165_orig_vid"
ORIG_PID_FILE="/data/local/tmp/dl165_orig_pid"

# Auto-detect ConfigFS (modern Android 4.14+) vs legacy android_usb (3.18/4.4).
if [ -d "/config/usb_gadget/g1" ]; then
    USB_BACKEND="configfs"
    GADGET_DIR="/config/usb_gadget/g1"
elif [ -d "/sys/kernel/config/usb_gadget/g1" ]; then
    USB_BACKEND="configfs"
    GADGET_DIR="/sys/kernel/config/usb_gadget/g1"
else
    USB_BACKEND="android_usb"
    ANDROID_USB="/sys/class/android_usb/android0"
fi

strip_0x() {
    case "$1" in
        0x*|0X*) echo "${1#??}" ;;
        *)       echo "$1" ;;
    esac
}

read_orient() {
    VAL="$(cat "${ORIENT_FILE}" 2>/dev/null || true)"
    if [ "${VAL}" = "portrait" ]; then
        echo "portrait"
    else
        echo "landscape"
    fi
}

read_res() {
    VAL="$(cat "${RES_FILE}" 2>/dev/null || true)"
    case "${VAL}" in
        1280x800|1600x900|1920x1080|1920x1200) echo "${VAL}" ;;
        *) echo "1280x800" ;;
    esac
}

compute_dims() {
    ORIENT="$(read_orient)"
    RES="$(read_res)"
    case "${RES}" in
        1600x900)  BW=1600; BH=900  ;;
        1920x1080) BW=1920; BH=1080 ;;
        1920x1200) BW=1920; BH=1200 ;;
        *)         BW=1280; BH=800  ;;
    esac
    if [ "${ORIENT}" = "portrait" ]; then
        W="${BH}"
        H="${BW}"
    else
        W="${BW}"
        H="${BH}"
    fi
}

current_usb_mode() {
    if [ "${USB_BACKEND}" = "configfs" ]; then
        RAW_VID="$(cat "${GADGET_DIR}/idVendor" 2>/dev/null || true)"
        RAW_PID="$(cat "${GADGET_DIR}/idProduct" 2>/dev/null || true)"
    else
        RAW_VID="$(cat "${ANDROID_USB}/idVendor" 2>/dev/null || true)"
        RAW_PID="$(cat "${ANDROID_USB}/idProduct" 2>/dev/null || true)"
    fi
    VID="$(strip_0x "${RAW_VID}" | tr 'A-F' 'a-f')"
    PID="$(strip_0x "${RAW_PID}" | tr 'A-F' 'a-f')"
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

stop_usb_adb_if_no_wifi() {
    TCP_PORT="$(getprop service.adb.tcp.port 2>/dev/null || true)"
    if [ -z "${TCP_PORT}" ] || [ "${TCP_PORT}" = "-1" ]; then
        setprop sys.usb.config none
        sleep 0.3
    fi
}

save_orig_vid_pid_configfs() {
    CUR_VID="$(strip_0x "$(cat "${GADGET_DIR}/idVendor" 2>/dev/null || true)" | tr 'A-F' 'a-f')"
    CUR_PID="$(strip_0x "$(cat "${GADGET_DIR}/idProduct" 2>/dev/null || true)" | tr 'A-F' 'a-f')"
    if [ -n "${CUR_VID}" ] && [ -n "${CUR_PID}" ] && \
       [ "${CUR_VID}" != "17e9" ] && [ "${CUR_VID}" != "1d50" ] && [ "${CUR_VID}" != "1d6b" ]; then
        echo "0x${CUR_VID}" > "${ORIG_VID_FILE}"
        echo "0x${CUR_PID}" > "${ORIG_PID_FILE}"
    fi
}

get_configfs_cfg_dir() {
    if [ -d "${GADGET_DIR}/configs/b.1" ]; then
        echo "${GADGET_DIR}/configs/b.1"
        return
    fi
    for D in "${GADGET_DIR}"/configs/*; do
        if [ -d "${D}" ]; then
            echo "${D}"
            return
        fi
    done
    echo "${GADGET_DIR}/configs/b.1"
}

get_udc_name() {
    UDC="$(getprop sys.usb.controller 2>/dev/null || true)"
    if [ -n "${UDC}" ] && [ -e "/sys/class/udc/${UDC}" ]; then
        echo "${UDC}"
        return
    fi
    for U in /sys/class/udc/*; do
        if [ -e "${U}" ]; then
            basename "${U}"
            return
        fi
    done
}

start_gadget_configfs() {
    VID="$1"
    PID="$2"
    PROTO="$3"
    MANUF="$4"
    PRODUCT="$5"
    compute_dims

    CFG_DIR="$(get_configfs_cfg_dir)"
    UDC="$(get_udc_name)"
    if [ -z "${UDC}" ]; then
        echo "[dl165_ctl] ERROR: No UDC found in /sys/class/udc/" >&2
        exit 1
    fi

    save_orig_vid_pid_configfs
    killall dl165d >/dev/null 2>&1 || true
    stop_usb_adb_if_no_wifi

    echo "" > "${GADGET_DIR}/UDC" 2>/dev/null || true
    sleep 0.25

    # Remove only function symlinks from the active config (never touch strings/).
    for LINK in "${CFG_DIR}"/*; do
        if [ -L "${LINK}" ]; then
            rm -f "${LINK}"
        fi
    done

    mkdir -p "${GADGET_DIR}/functions/ffs.dl165"
    ln -sf "${GADGET_DIR}/functions/ffs.dl165" "${CFG_DIR}/f1"

    mkdir -p "${FFS_DIR}"
    if ! mountpoint -q "${FFS_DIR}" 2>/dev/null; then
        mount -t functionfs dl165 "${FFS_DIR}"
    fi

    echo "0x${VID}"  > "${GADGET_DIR}/idVendor"
    echo "0x${PID}"  > "${GADGET_DIR}/idProduct"
    if [ -d "${GADGET_DIR}/strings/0x409" ]; then
        echo "${MANUF}"   > "${GADGET_DIR}/strings/0x409/manufacturer"
        echo "${PRODUCT}" > "${GADGET_DIR}/strings/0x409/product"
    fi

    nohup "${DAEMON}" \
        --proto "${PROTO}" \
        --ffs "${FFS_DIR}" \
        --udc-file "${GADGET_DIR}/UDC" \
        --udc "${UDC}" \
        --tcp-port 5565 \
        --width "${W}" \
        --height "${H}" \
        </dev/null >"${LOG}" 2>&1 &
    echo "${ORIENT}" > "${RUN_ORIENT_FILE}"
    echo "${RES}" > "${RUN_RES_FILE}"
    sleep 0.5
}

stop_restore_adb_configfs() {
    CFG_DIR="$(get_configfs_cfg_dir)"
    killall dl165d >/dev/null 2>&1 || true
    rm -f "${RUN_ORIENT_FILE}" "${RUN_RES_FILE}"
    sleep 0.25

    echo "" > "${GADGET_DIR}/UDC" 2>/dev/null || true
    sleep 0.2
    if [ -L "${CFG_DIR}/f1" ]; then
        rm -f "${CFG_DIR}/f1"
    fi
    if [ -f "${ORIG_VID_FILE}" ] && [ -f "${ORIG_PID_FILE}" ]; then
        cat "${ORIG_VID_FILE}" > "${GADGET_DIR}/idVendor" 2>/dev/null || true
        cat "${ORIG_PID_FILE}" > "${GADGET_DIR}/idProduct" 2>/dev/null || true
    fi
    setprop sys.usb.config none
    sleep 0.3
    setprop sys.usb.config adb
}

start_gadget_android_usb() {
    VID="$1"
    PID="$2"
    PROTO="$3"
    MANUF="$4"
    PRODUCT="$5"
    compute_dims

    killall dl165d >/dev/null 2>&1 || true
    stop_usb_adb_if_no_wifi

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
    echo "${RES}" > "${RUN_RES_FILE}"
    sleep 0.5
}

stop_restore_adb_android_usb() {
    killall dl165d >/dev/null 2>&1 || true
    rm -f "${RUN_ORIENT_FILE}" "${RUN_RES_FILE}"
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

start_gadget() {
    if [ "${USB_BACKEND}" = "configfs" ]; then
        start_gadget_configfs "$@"
    else
        start_gadget_android_usb "$@"
    fi
}

restart_active_mode() {
    CUR_MODE="$(current_usb_mode)"
    case "${CUR_MODE}" in
        udl)  start_gadget "17e9" "02ee" "dl165" "DisplayLink" "FireHD10-DL165" ;;
        gud)  start_gadget "1d50" "614d" "gud"   "FireHD10"    "FireHD10-GUD" ;;
        test) start_gadget "1d6b" "0165" "dl165" "DisplayLink" "FireHD10-DL165" ;;
        *)    return 0 ;; # Never disturb USB ADB mode.
    esac
}

apply_orientation() {
    TARGET="$1"
    echo "${TARGET}" > "${ORIENT_FILE}"
    RUN_ORIENT="$(cat "${RUN_ORIENT_FILE}" 2>/dev/null || true)"
    if [ "${RUN_ORIENT}" = "${TARGET}" ]; then
        return 0
    fi
    restart_active_mode
}

apply_resolution() {
    TARGET="$1"
    echo "${TARGET}" > "${RES_FILE}"
    RUN_RES="$(cat "${RUN_RES_FILE}" 2>/dev/null || true)"
    if [ "${RUN_RES}" = "${TARGET}" ]; then
        return 0
    fi
    restart_active_mode
}

case "${MODE}" in
    udl)              start_gadget "17e9" "02ee" "dl165" "DisplayLink" "FireHD10-DL165" ;;
    gud)              start_gadget "1d50" "614d" "gud"   "FireHD10"    "FireHD10-GUD" ;;
    test)             start_gadget "1d6b" "0165" "dl165" "DisplayLink" "FireHD10-DL165" ;;
    adb)
        if [ "${USB_BACKEND}" = "configfs" ]; then
            stop_restore_adb_configfs
        else
            stop_restore_adb_android_usb
        fi
        ;;
    orient_landscape) apply_orientation "landscape" ;;
    orient_portrait)  apply_orientation "portrait" ;;
    res_1280x800)     apply_resolution "1280x800" ;;
    res_1600x900)     apply_resolution "1600x900" ;;
    res_1920x1080)    apply_resolution "1920x1080" ;;
    res_1920x1200)    apply_resolution "1920x1200" ;;
    *)
        echo "Usage: $0 {udl|gud|test|adb|orient_landscape|orient_portrait|res_1280x800|res_1600x900|res_1920x1080|res_1920x1200}" >&2
        exit 1
        ;;
esac
