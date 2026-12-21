#!/usr/bin/env bash
# build-android-daemon.sh — Cross-compiles `dl165d` and `dl165_ctl_srv` for both
# ARM64 (`arm64-v8a`) and 32-bit ARM (`armeabi-v7a`) Android using NDK clang.
set -euo pipefail

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
NDK="${ANDROID_SDK_ROOT:-/opt/android-sdk}/ndk/25.2.9519653"
LLVM_BIN="${NDK}/toolchains/llvm/prebuilt/linux-x86_64/bin"

build_arch() {
  local label="$1"
  local cc="$2"
  local out_dir="$3"
  mkdir -p "${out_dir}"

  echo "==> Cross-compiling dl165d and dl165_ctl_srv for ${label}..."
  "${cc}" -std=c11 -Wall -Wextra -Wpedantic -O2 \
    -I"${REPO_ROOT}/core" \
    -I"${REPO_ROOT}/daemon" \
    "${REPO_ROOT}/core/edid.c" \
    "${REPO_ROOT}/core/framebuffer.c" \
    "${REPO_ROOT}/core/dl165_vram.c" \
    "${REPO_ROOT}/core/dl165_ep0.c" \
    "${REPO_ROOT}/core/dl165_huffman.c" \
    "${REPO_ROOT}/core/dl165_proto.c" \
    "${REPO_ROOT}/core/lz4_block.c" \
    "${REPO_ROOT}/core/gud_proto.c" \
    "${REPO_ROOT}/daemon/shm_fb.c" \
    "${REPO_ROOT}/daemon/tcp_bridge.c" \
    "${REPO_ROOT}/daemon/ffs_usb.c" \
    "${REPO_ROOT}/daemon/backend_dl165.c" \
    "${REPO_ROOT}/daemon/backend_gud.c" \
    "${REPO_ROOT}/daemon/dl165d.c" \
    -o "${out_dir}/dl165d"

  "${cc}" -std=c11 -Wall -Wextra -Wpedantic -O2 \
    "${REPO_ROOT}/daemon/dl165_ctl_srv.c" \
    -o "${out_dir}/dl165_ctl_srv"

  ls -lh "${out_dir}/dl165d" "${out_dir}/dl165_ctl_srv"
}

build_arch "aarch64-linux-android26"      "${LLVM_BIN}/aarch64-linux-android26-clang"      "${REPO_ROOT}/build-android-arm64"
build_arch "armv7a-linux-androideabi26"   "${LLVM_BIN}/armv7a-linux-androideabi26-clang"   "${REPO_ROOT}/build-android-armv7"
