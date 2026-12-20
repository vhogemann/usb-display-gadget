#!/system/bin/sh
# Magisk / KernelSU module installer for USB Display Gadget (DL-165 & GUD).
SKIPUNZIP=0

case "${ARCH:-}" in
  arm64) ABI="arm64-v8a" ;;
  arm)   ABI="armeabi-v7a" ;;
  *)
    abort "! Unsupported CPU architecture: ${ARCH:-unknown} (need arm64 or arm)"
    ;;
esac

ui_print "- USB Display Gadget: installing ${ABI} binaries..."
if [ ! -f "${MODPATH}/bin/${ABI}/dl165d" ] || [ ! -f "${MODPATH}/bin/${ABI}/dl165_ctl_srv" ]; then
  abort "! Missing prebuilt binaries for ${ABI}"
fi

cp -f "${MODPATH}/bin/${ABI}/dl165d" "${MODPATH}/bin/dl165d"
cp -f "${MODPATH}/bin/${ABI}/dl165_ctl_srv" "${MODPATH}/bin/dl165_ctl_srv"
rm -rf "${MODPATH}/bin/arm64-v8a" "${MODPATH}/bin/armeabi-v7a"

set_perm_recursive "${MODPATH}/bin" 0 0 0755 0755
set_perm "${MODPATH}/service.sh" 0 0 0755

if [ -d "/config/usb_gadget/g1" ] || [ -d "/sys/kernel/config/usb_gadget/g1" ]; then
  ui_print "- Detected USB backend: ConfigFS (zero kernel patches needed for GUD!)"
elif [ -d "/sys/class/android_usb/android0" ]; then
  ui_print "- Detected USB backend: legacy android_usb (requires EP0 patch for DL-165/GUD)"
else
  ui_print "! Warning: no ConfigFS or android_usb gadget path found yet"
fi

ui_print "- Install the companion APK (usb-display-gadget-*.apk) and reboot."
