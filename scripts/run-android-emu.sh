#!/usr/bin/env bash
# run-android-emu.sh — Run INSIDE `dl165-android` container (`./scripts/dev-shell.sh android`).
#
# Boots the `suez_api30` Android 11 KVM emulator (1920x1200, 2 GB RAM),
# sets up `adb reverse tcp:5565 tcp:5565` to reach `dl165d --tcp-port 5565`,
# installs `dl165-display.apk`, and launches the fullscreen receiver app.
set -euo pipefail

APK="/workspace/android-app/build/dl165-display.apk"
if [[ ! -f "$APK" ]]; then
  /workspace/android-app/build-apk.sh
fi

# Prefer XWayland/X11 for Qt-based Android Emulator inside container
export QT_QPA_PLATFORM="${QT_QPA_PLATFORM:-xcb}"

echo "==> Starting suez_api30 Android 11 KVM emulator..."
emulator -avd suez_api30 \
  -gpu host \
  -no-audio \
  -no-boot-anim \
  -no-snapshot \
  -no-metrics \
  -port 5554 &
EMU_PID=$!
trap 'kill "$EMU_PID" 2>/dev/null || true' EXIT

echo "==> Waiting for emulator-5554 to finish booting..."
adb -s emulator-5554 wait-for-device
while [[ "$(adb -s emulator-5554 shell getprop sys.boot_completed 2>/dev/null | tr -d '\r')" != "1" ]]; do
  sleep 2
done

echo "==> Setting up adb reverse tcp:5565 -> host 127.0.0.1:5565..."
adb -s emulator-5554 reverse tcp:5565 tcp:5565

echo "==> Installing and launching DL-165 USB Display app..."
adb -s emulator-5554 install -r "$APK"
adb -s emulator-5554 shell am start -n com.firehd10.dl165/.MainActivity

echo "==> Running! Close the emulator window or press Ctrl+C to stop."
wait "$EMU_PID"
