#!/usr/bin/env bash
# build-release.sh — Builds distributable Phase 5 release artifacts:
#   - dist/usb-display-gadget-magisk-<ver>.zip   (Magisk / KernelSU module)
#   - dist/usb-display-gadget-<ver>.apk          (Tri-ABI signed Android APK)
#   - dist/SHA256SUMS.txt
#
# Run inside `dl165-android-build` (or `dl165-android`):
#   docker run --rm --user 1000:1000 -e HOME=/tmp \
#     -v "$PWD:/workspace" -w /workspace dl165-android-build ./scripts/build-release.sh [v1.0.0]
set -euo pipefail

VER="${1:-v1.0.0}"
REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
DIST_DIR="${REPO_ROOT}/dist"
STAGE_DIR="${DIST_DIR}/magisk-stage"

rm -rf "${DIST_DIR}"
mkdir -p "${STAGE_DIR}/bin/arm64-v8a" "${STAGE_DIR}/bin/armeabi-v7a"

echo "==> Building ARM64 + ARMv7 native daemons..."
"${REPO_ROOT}/scripts/build-android-daemon.sh"

echo "==> Building tri-ABI Android APK (x86_64, arm64-v8a, armeabi-v7a)..."
"${REPO_ROOT}/android-app/build-apk.sh"

echo "==> Staging Magisk / KernelSU module (${VER})..."
cp -a "${REPO_ROOT}/magisk-module/." "${STAGE_DIR}/"
sed -i "s/^version=.*/version=${VER}/" "${STAGE_DIR}/module.prop"

cp "${REPO_ROOT}/build-android-arm64/dl165d"        "${STAGE_DIR}/bin/arm64-v8a/dl165d"
cp "${REPO_ROOT}/build-android-arm64/dl165_ctl_srv" "${STAGE_DIR}/bin/arm64-v8a/dl165_ctl_srv"
cp "${REPO_ROOT}/build-android-armv7/dl165d"        "${STAGE_DIR}/bin/armeabi-v7a/dl165d"
cp "${REPO_ROOT}/build-android-armv7/dl165_ctl_srv" "${STAGE_DIR}/bin/armeabi-v7a/dl165_ctl_srv"
cp "${REPO_ROOT}/scripts/tablet/dl165_ctl.sh"       "${STAGE_DIR}/bin/dl165_ctl.sh"

chmod 0755 \
  "${STAGE_DIR}/customize.sh" \
  "${STAGE_DIR}/service.sh" \
  "${STAGE_DIR}/META-INF/com/google/android/update-binary" \
  "${STAGE_DIR}/bin/dl165_ctl.sh" \
  "${STAGE_DIR}/bin/arm64-v8a/dl165d" \
  "${STAGE_DIR}/bin/arm64-v8a/dl165_ctl_srv" \
  "${STAGE_DIR}/bin/armeabi-v7a/dl165d" \
  "${STAGE_DIR}/bin/armeabi-v7a/dl165_ctl_srv"

ZIP_OUT="${DIST_DIR}/usb-display-gadget-magisk-${VER}.zip"
APK_OUT="${DIST_DIR}/usb-display-gadget-${VER}.apk"

python3 - "${STAGE_DIR}" "${ZIP_OUT}" << 'PYEOF'
import os, sys, zipfile
stage_dir, zip_path = sys.argv[1], sys.argv[2]
with zipfile.ZipFile(zip_path, "w", compression=zipfile.ZIP_DEFLATED) as zf:
    for root, dirs, files in os.walk(stage_dir):
        dirs.sort()
        for name in sorted(files):
            full = os.path.join(root, name)
            rel = os.path.relpath(full, stage_dir)
            zi = zipfile.ZipInfo.from_file(full, rel)
            zi.compress_type = zipfile.ZIP_DEFLATED
            with open(full, "rb") as f:
                zf.writestr(zi, f.read())
PYEOF

rm -rf "${STAGE_DIR}"
cp "${REPO_ROOT}/android-app/build/dl165-display.apk" "${APK_OUT}"

(cd "${DIST_DIR}" && sha256sum "$(basename "${ZIP_OUT}")" "$(basename "${APK_OUT}")" > SHA256SUMS.txt)

echo "==> Release artifacts ready in ${DIST_DIR}:"
ls -lh "${DIST_DIR}"
cat "${DIST_DIR}/SHA256SUMS.txt"
