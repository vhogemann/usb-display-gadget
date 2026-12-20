#!/usr/bin/env bash
# build-android-daemon.sh — Cross-compiles `dl165d` for ARM64 Android (Fire HD 10 / suez)
# inside the `dl165-android` container using Android NDK's clang toolchain.
set -euo pipefail

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
NDK="${ANDROID_SDK_ROOT:-/opt/android-sdk}/ndk/25.2.9519653"
CC="${NDK}/toolchains/llvm/prebuilt/linux-x86_64/bin/aarch64-linux-android26-clang"

OUT_DIR="${REPO_ROOT}/build-android-arm64"
mkdir -p "${OUT_DIR}"

echo "==> Cross-compiling dl165d and dl165_ctl_srv for aarch64-linux-android26..."
"${CC}" -std=c11 -Wall -Wextra -Wpedantic -O2 \
  -I"${REPO_ROOT}/core" \
  "${REPO_ROOT}/core/edid.c" \
  "${REPO_ROOT}/core/framebuffer.c" \
  "${REPO_ROOT}/core/dl165_proto.c" \
  "${REPO_ROOT}/core/lz4_block.c" \
  "${REPO_ROOT}/core/gud_proto.c" \
  "${REPO_ROOT}/daemon/dl165d.c" \
  -o "${OUT_DIR}/dl165d"

"${CC}" -std=c11 -Wall -Wextra -Wpedantic -O2 \
  "${REPO_ROOT}/daemon/dl165_ctl_srv.c" \
  -o "${OUT_DIR}/dl165_ctl_srv"

ls -lh "${OUT_DIR}/dl165d" "${OUT_DIR}/dl165_ctl_srv"
