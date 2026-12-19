#!/usr/bin/env bash
# win11-vm.sh — Manage a local Windows 11 KVM debug VM via Podman (dockurr/windows)
# for capturing and debugging DisplayLink DL-165 (17e9:02ee) USB traffic.
#
# VM disk/storage defaults to ../win11-vm outside the git repo (override with WIN11_VM_DIR).
#
# Usage:
#   ./scripts/win11-vm.sh start          # Initial install / no USB passthrough
#   ./scripts/win11-vm.sh start --usb    # Pass through 17e9:02ee to QEMU/Windows
#   ./scripts/win11-vm.sh attach         # Hot-attach current 17e9:02ee via hostdevice
#   ./scripts/win11-vm.sh detach         # Hot-detach dl165 from QEMU
#   ./scripts/win11-vm.sh stop           # Cleanly shut down & remove container (keeps disk)
#   ./scripts/win11-vm.sh logs           # Follow container logs
#   ./scripts/win11-vm.sh status         # Show container and host udl.ko status
set -euo pipefail

CONTAINER_NAME="win11-dl165"
IMAGE="docker.io/dockurr/windows"
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
STORAGE_DIR="${WIN11_VM_DIR:-$(cd "${SCRIPT_DIR}/../.." && pwd)/win11-vm}"

cmd_start() {
  local with_usb=0
  if [[ "${1:-}" == "--usb" ]]; then
    with_usb=1
  elif [[ -n "${1:-}" ]]; then
    echo "Unknown option: $1" >&2
    echo "Usage: $0 start [--usb]" >&2
    exit 1
  fi

  mkdir -p "${STORAGE_DIR}"

  if podman container exists "${CONTAINER_NAME}" 2>/dev/null; then
    echo "Container '${CONTAINER_NAME}' already exists. Run '$0 stop' first to recreate it." >&2
    exit 1
  fi

  local podman_args=(
    -d
    --name "${CONTAINER_NAME}"
    --device=/dev/kvm:/dev/kvm
    --device=/dev/net/tun:/dev/net/tun
    --cap-add=NET_ADMIN
    -p 8006:8006
    -p 3389:3389/tcp
    -p 3389:3389/udp
    -e VERSION=11
    -e RAM_SIZE=4G
    -e CPU_CORES=4
    -e DISK_SIZE=64G
    -v "${STORAGE_DIR}:/storage:Z"
  )

  if [[ "${with_usb}" -eq 1 ]]; then
    if lsmod | grep -q '^udl '; then
      echo "WARNING: Host kernel module 'udl' is currently loaded!" >&2
      echo "         Fedora/Mutter may claim 17e9:02ee before the VM sees it." >&2
      echo "         See ${SCRIPT_DIR}/98-dl165-win11-vm.rules for optional host setup." >&2
    fi
    podman_args+=(
      --security-opt label=disable
      -v /dev/bus/usb:/dev/bus/usb
      -e "ARGUMENTS=-device usb-host,id=dl165,vendorid=0x17e9,productid=0x02ee"
    )
    echo "==> Starting ${CONTAINER_NAME} WITH USB passthrough for 17e9:02ee..."
  else
    echo "==> Starting ${CONTAINER_NAME} (no USB passthrough)..."
  fi

  podman run "${podman_args[@]}" "${IMAGE}"

  echo "==> Web console: http://localhost:8006"
  echo "==> RDP:         127.0.0.1:3389 (default user: Docker, blank password)"
  echo "==> Logs:        $0 logs"
}

cmd_attach() {
  local dev_path=""
  local d vid pid bus dev
  for d in /sys/bus/usb/devices/[0-9]*; do
    [[ -f "${d}/idVendor" && -f "${d}/idProduct" ]] || continue
    vid="$(cat "${d}/idVendor")"
    pid="$(cat "${d}/idProduct")"
    if [[ "${vid}" == "17e9" && "${pid}" == "02ee" ]]; then
      bus="$(cat "${d}/busnum")"
      dev="$(cat "${d}/devnum")"
      printf -v dev_path "/dev/bus/usb/%03d/%03d" "${bus}" "${dev}"
      break
    fi
  done

  if [[ -z "${dev_path}" ]]; then
    echo "No USB device matching 17e9:02ee found in /sys/bus/usb/devices." >&2
    exit 1
  fi

  if ! podman exec "${CONTAINER_NAME}" test -e "${dev_path}"; then
    echo "Device ${dev_path} is not visible inside container '${CONTAINER_NAME}'." >&2
    echo "Make sure the VM was started with '$0 start --usb'." >&2
    exit 1
  fi

  echo "==> Hot-attaching ${dev_path} (17e9:02ee) to QEMU..."
  podman exec -i "${CONTAINER_NAME}" python3 - "${dev_path}" << 'PYEOF'
import socket, sys, time

dev_path = sys.argv[1]
s = socket.socket(socket.AF_UNIX)
s.connect("/run/shm/monitor.sock")
s.settimeout(1.5)

def run(cmd, wait=0.4):
    s.sendall((cmd + "\n").encode())
    time.sleep(wait)
    try:
        return s.recv(8192).decode(errors="ignore")
    except socket.timeout:
        return ""

# Drain banner
try:
    s.recv(4096)
except socket.timeout:
    pass

print(run("device_del dl165", 0.5))
print(run(f"device_add usb-host,id=dl165,hostdevice={dev_path}", 0.8))
print(run("info usb", 0.4))
PYEOF
}

cmd_detach() {
  echo "==> Hot-detaching dl165 from QEMU..."
  podman exec -i "${CONTAINER_NAME}" python3 - << 'PYEOF'
import socket, time

s = socket.socket(socket.AF_UNIX)
s.connect("/run/shm/monitor.sock")
s.settimeout(1.5)

def run(cmd, wait=0.4):
    s.sendall((cmd + "\n").encode())
    time.sleep(wait)
    try:
        return s.recv(8192).decode(errors="ignore")
    except socket.timeout:
        return ""

try:
    s.recv(4096)
except socket.timeout:
    pass

print(run("device_del dl165", 0.5))
print(run("info usb", 0.4))
PYEOF
}

cmd_stop() {
  if ! podman container exists "${CONTAINER_NAME}" 2>/dev/null; then
    echo "Container '${CONTAINER_NAME}' is not present."
    return 0
  fi
  echo "==> Stopping ${CONTAINER_NAME} (up to 120s for clean Windows shutdown)..."
  podman stop -t 120 "${CONTAINER_NAME}"
  podman rm "${CONTAINER_NAME}"
  echo "==> Stopped and removed container. VM disk preserved at ${STORAGE_DIR}."
}

cmd_logs() {
  podman logs -f "${CONTAINER_NAME}"
}

cmd_status() {
  echo "=== Container (${CONTAINER_NAME}) ==="
  if podman container exists "${CONTAINER_NAME}" 2>/dev/null; then
    podman ps -a --filter "name=^${CONTAINER_NAME}$"
  else
    echo "Not created."
  fi

  echo "=== Host udl.ko ==="
  if lsmod | grep -q '^udl '; then
    lsmod | grep '^udl '
  else
    echo "Not loaded."
  fi

  echo "=== USB 17e9:02ee ==="
  lsusb -d 17e9:02ee 2>/dev/null || echo "Not currently attached."

  echo "=== VM storage ==="
  du -sh "${STORAGE_DIR}" 2>/dev/null || echo "${STORAGE_DIR} (missing)"
}

case "${1:-status}" in
  start)
    shift
    cmd_start "$@"
    ;;
  attach)
    cmd_attach
    ;;
  detach)
    cmd_detach
    ;;
  stop)
    cmd_stop
    ;;
  logs)
    cmd_logs
    ;;
  status)
    cmd_status
    ;;
  *)
    echo "Usage: $0 {start [--usb]|attach|detach|stop|logs|status}" >&2
    exit 1
    ;;
esac
