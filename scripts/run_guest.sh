#!/usr/bin/env bash
set -euo pipefail

# Helper script inside Linux guest to load vgpu_drm.ko and start vgpu-wayland-proxy.

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"

KO="$REPO_ROOT/guest/kernel/vgpu_drm/vgpu_drm.ko"
PROXY="$REPO_ROOT/guest/proxy/build/vgpu-wayland-proxy"

if ! lsmod | grep -q '^vgpu_drm '; then
    echo "[guest] loading $KO..."
    sudo insmod "$KO"
    sleep 0.2
fi

# Ensure current user can access the new render node
for dev in /dev/dri/renderD*; do
    if [[ -e "$dev" ]]; then
        sudo chmod 666 "$dev" || true
    fi
done

if [[ -e /dev/virtio-ports/org.vgpu.ctrl.0 ]]; then
    sudo chmod 666 /dev/virtio-ports/org.vgpu.ctrl.0 || true
fi

export XDG_RUNTIME_DIR="${XDG_RUNTIME_DIR:-/run/user/$(id -u)}"
mkdir -p "$XDG_RUNTIME_DIR"

echo "[guest] starting vgpu-wayland-proxy..."
exec "$PROXY" "$@"
