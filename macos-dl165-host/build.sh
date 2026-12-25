#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/.." && pwd)"
BUILD_DIR="${SCRIPT_DIR}/build"
OBJ_DIR="${BUILD_DIR}/obj"
APP_BUNDLE="${BUILD_DIR}/DL165Display.app"
APP_MACOS="${APP_BUNDLE}/Contents/MacOS"
APP_RESOURCES="${APP_BUNDLE}/Contents/Resources"

mkdir -p "${OBJ_DIR}" "${APP_MACOS}" "${APP_RESOURCES}"

echo "==> Compiling C11 & Objective-C modules"
clang -std=c11 -Wall -Wextra -Wpedantic -Werror -O2 \
    -I"${SCRIPT_DIR}" \
    -c "${SCRIPT_DIR}/dl165_wire.c" \
    -o "${OBJ_DIR}/dl165_wire.o"

clang -std=c11 -Wall -Wextra -Wpedantic -Werror -O2 \
    -I"${SCRIPT_DIR}" \
    -c "${SCRIPT_DIR}/usb_iokit.c" \
    -o "${OBJ_DIR}/usb_iokit.o"

clang -fobjc-arc -Wall -Wextra -Werror -O2 \
    -I"${SCRIPT_DIR}" \
    -c "${SCRIPT_DIR}/virtual_display_bridge.m" \
    -o "${OBJ_DIR}/virtual_display_bridge.o"

echo "==> Building & running dl165_wire round-trip unit tests"
clang -std=c11 -Wall -Wextra -Wpedantic -Werror -O2 \
    -I"${SCRIPT_DIR}" -I"${REPO_ROOT}/core" \
    "${SCRIPT_DIR}/test_dl165_wire.c" \
    "${SCRIPT_DIR}/dl165_wire.c" \
    "${REPO_ROOT}/core/dl165_proto.c" \
    "${REPO_ROOT}/core/dl165_vram.c" \
    "${REPO_ROOT}/core/dl165_ep0.c" \
    "${REPO_ROOT}/core/dl165_huffman.c" \
    "${REPO_ROOT}/core/edid.c" \
    "${REPO_ROOT}/core/framebuffer.c" \
    -o "${BUILD_DIR}/test_dl165_wire"
"${BUILD_DIR}/test_dl165_wire"

echo "==> Compiling Swift menu-bar app & linking DL165Display"
mkdir -p "${BUILD_DIR}/module-cache"
swiftc -swift-version 5 -O \
    -module-cache-path "${BUILD_DIR}/module-cache" \
    -import-objc-header "${SCRIPT_DIR}/bridging_header.h" \
    -I"${SCRIPT_DIR}" \
    "${SCRIPT_DIR}/MenuBarIcon.swift" \
    "${SCRIPT_DIR}/ScreenCapture.swift" \
    "${SCRIPT_DIR}/DisplaySession.swift" \
    "${SCRIPT_DIR}/AppDelegate.swift" \
    "${SCRIPT_DIR}/main.swift" \
    "${OBJ_DIR}/dl165_wire.o" \
    "${OBJ_DIR}/usb_iokit.o" \
    "${OBJ_DIR}/virtual_display_bridge.o" \
    -framework IOKit \
    -framework CoreFoundation \
    -framework CoreGraphics \
    -framework ScreenCaptureKit \
    -framework CoreVideo \
    -framework CoreMedia \
    -framework Cocoa \
    -o "${APP_MACOS}/DL165Display"

echo "==> Assembling & signing DL165Display.app"
cp "${SCRIPT_DIR}/Info.plist" "${APP_BUNDLE}/Contents/Info.plist"
cp "${SCRIPT_DIR}/AppIcon.icns" "${APP_RESOURCES}/AppIcon.icns"

# Use an explicit signing identity if provided, else "DL165Display Dev" if present, else ad-hoc ("-").
SIGN_ID="${DL165_CODESIGN_IDENTITY:-}"
if [ -z "${SIGN_ID}" ]; then
    if security find-identity -v -p codesigning 2>/dev/null | grep -q '"DL165Display Dev"'; then
        SIGN_ID="DL165Display Dev"
    else
        SIGN_ID="-"
    fi
fi
codesign --force --deep --sign "${SIGN_ID}" "${APP_BUNDLE}"
touch "${APP_BUNDLE}"

echo "==> Built: ${APP_BUNDLE}"
