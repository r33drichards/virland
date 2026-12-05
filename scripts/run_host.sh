#!/usr/bin/env bash
set -euo pipefail

# Helper script to prepare the 256 MiB ivshmem-plain backing file and launch VgpuHost.
#
# For sandboxed macOS UTM installs, QEMUHelper's working directory and sandboxed
# App Group container is:
#   VGPU_DIR="$HOME/Library/Group Containers/WDNLXAD4W8.com.utmapp.UTM"
# Relative paths (vgpu_shm.bin, vgpu_ctrl.sock) in UTM's QEMU Arguments resolve
# directly into this directory with no space-escaping or sandbox issues.

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"

UTM_GROUP_DIR="$HOME/Library/Group Containers/WDNLXAD4W8.com.utmapp.UTM"
if [[ -d "$UTM_GROUP_DIR" ]]; then
    DEFAULT_DIR="$UTM_GROUP_DIR"
else
    DEFAULT_DIR="/tmp/vgpu"
fi

VGPU_DIR="${VGPU_DIR:-$DEFAULT_DIR}"
SHM_PATH="${VGPU_SHM_PATH:-$VGPU_DIR/vgpu_shm.bin}"
SOCK_PATH="${VGPU_CTRL_SOCK:-$VGPU_DIR/vgpu_ctrl.sock}"
SHM_SIZE_MB="${VGPU_SHM_SIZE_MB:-256}"
MODE="${VGPU_CTRL_MODE:-connect-unix}" # connect-unix | listen-unix | listen-tcp
TCP_PORT="${VGPU_TCP_PORT:-5900}"

mkdir -p "$VGPU_DIR"

if [[ ! -f "$SHM_PATH" ]]; then
    echo "[host] creating ${SHM_SIZE_MB} MiB ivshmem backing file at $SHM_PATH"
    truncate -s "$((SHM_SIZE_MB * 1024 * 1024))" "$SHM_PATH"
fi

BIN="$REPO_ROOT/host/.build/release/VgpuHost"
if [[ ! -x "$BIN" ]]; then
    BIN="$REPO_ROOT/host/.build/debug/VgpuHost"
fi
if [[ ! -x "$BIN" ]]; then
    echo "[host] building VgpuHost..."
    swift build --disable-sandbox -c release --package-path "$REPO_ROOT/host"
    BIN="$REPO_ROOT/host/.build/release/VgpuHost"
fi

echo "=== QEMU / UTM Additional Arguments (macOS UTM: nvdimm + virtio-serial) ==="
if [[ "$VGPU_DIR" == "$UTM_GROUP_DIR" ]]; then
    echo "-M virt,gic-version=3,nvdimm=on"
    echo "-m 4096,slots=2,maxmem=8G"
    echo "-object memory-backend-file,id=vgpu_shm,share=on,mem-path=vgpu_shm.bin,size=${SHM_SIZE_MB}M"
    echo "-device nvdimm,id=nv0,memdev=vgpu_shm"
    echo "-chardev socket,id=vgpu_ctrl,path=vgpu_ctrl.sock,server=on,wait=off"
    echo "-device virtserialport,chardev=vgpu_ctrl,name=org.vgpu.ctrl.0"
else
    echo "-M virt,gic-version=3,nvdimm=on"
    echo "-m 4096,slots=2,maxmem=8G"
    echo "-object memory-backend-file,id=vgpu_shm,share=on,mem-path=$SHM_PATH,size=${SHM_SIZE_MB}M"
    echo "-device nvdimm,id=nv0,memdev=vgpu_shm"
    echo "-device virtio-serial-pci"
    echo "-chardev socket,id=vgpu_ctrl,path=$SOCK_PATH,server=on,wait=off"
    echo "-device virtserialport,chardev=vgpu_ctrl,name=org.vgpu.ctrl.0"
fi
echo "============================================================================"

case "$MODE" in
    connect-unix)
        exec "$BIN" --shm "$SHM_PATH" --shm-size-mb "$SHM_SIZE_MB" --connect-unix "$SOCK_PATH" "$@"
        ;;
    listen-unix)
        exec "$BIN" --shm "$SHM_PATH" --shm-size-mb "$SHM_SIZE_MB" --listen-unix "$SOCK_PATH" "$@"
        ;;
    listen-tcp)
        exec "$BIN" --shm "$SHM_PATH" --shm-size-mb "$SHM_SIZE_MB" --listen-tcp "$TCP_PORT" "$@"
        ;;
    *)
        echo "Unknown VGPU_CTRL_MODE: $MODE" >&2
        exit 1
        ;;
esac
