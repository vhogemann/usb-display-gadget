#!/usr/bin/env bash
# Portable dev container launcher (uses podman if available, else docker)
# Usage: ./scripts/dev-shell.sh [core|android|kernel]
set -euo pipefail

STAGE="${1:-core}"
case "$STAGE" in
  core)    TARGET="core-dev";    IMAGE="dl165-core" ;;
  android) TARGET="android-dev"; IMAGE="dl165-android" ;;
  kernel)  TARGET="kernel-dev";  IMAGE="dl165-kernel" ;;
  *)
    echo "Usage: $0 [core|android|kernel]" >&2
    exit 1
    ;;
esac

if command -v podman >/dev/null 2>&1; then
  RT="podman"
  SELINUX_OPT=":Z"
elif command -v docker >/dev/null 2>&1; then
  RT="docker"
  SELINUX_OPT=""
else
  echo "Neither podman nor docker found in PATH." >&2
  exit 1
fi

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"

if ! "$RT" image exists "$IMAGE" 2>/dev/null; then
  echo "Building $IMAGE (target: $TARGET)..."
  "$RT" build --target "$TARGET" -t "$IMAGE" "$REPO_ROOT"
fi

ARGS=(
  run --rm -it
  --net=host
  -v "${REPO_ROOT}:/workspace${SELINUX_OPT}"
  -v "/dev/shm:/dev/shm"
  -w /workspace
)

# Pass Wayland / X11 display sockets for SDL2 preview & Android Emulator
if [[ -n "${XDG_RUNTIME_DIR:-}" && -n "${WAYLAND_DISPLAY:-}" && -S "${XDG_RUNTIME_DIR}/${WAYLAND_DISPLAY}" ]]; then
  ARGS+=(
    -e "XDG_RUNTIME_DIR=/tmp/xdg"
    -e "WAYLAND_DISPLAY=${WAYLAND_DISPLAY}"
    -v "${XDG_RUNTIME_DIR}/${WAYLAND_DISPLAY}:/tmp/xdg/${WAYLAND_DISPLAY}"
  )
fi
# Pass X11 / XWayland socket + live Xauthority cookie (needed by Qt Android Emulator)
X11_DISPLAY="${DISPLAY:-}"
if [[ -z "$X11_DISPLAY" && -S /tmp/.X11-unix/X0 ]]; then
  X11_DISPLAY=":0"
fi
if [[ -n "$X11_DISPLAY" && -d /tmp/.X11-unix ]]; then
  ARGS+=(
    -e "DISPLAY=${X11_DISPLAY}"
    -e "QT_X11_NO_MITSHM=1"
    -v "/tmp/.X11-unix:/tmp/.X11-unix"
  )
  XAUTH_FILE="${XAUTHORITY:-}"
  if [[ -z "$XAUTH_FILE" || ! -f "$XAUTH_FILE" ]]; then
    XAUTH_FILE="$(ls -t "${XDG_RUNTIME_DIR:-/run/user/$(id -u)}"/.mutter-Xwaylandauth.* 2>/dev/null | head -n 1 || true)"
  fi
  if [[ -n "$XAUTH_FILE" && -f "$XAUTH_FILE" ]]; then
    ARGS+=(-e "XAUTHORITY=/tmp/.Xauthority" -v "${XAUTH_FILE}:/tmp/.Xauthority:ro")
  fi
fi

# Pass GPU & KVM acceleration when available
[[ -e /dev/kvm ]] && ARGS+=(--device /dev/kvm)
[[ -d /dev/dri ]] && ARGS+=(--device /dev/dri)

# Disable SELinux label confinement if running privileged/GUI/KVM on Podman
if [[ "$RT" == "podman" ]]; then
  ARGS+=(--security-opt label=disable)
fi

exec "$RT" "${ARGS[@]}" "$IMAGE" bash
