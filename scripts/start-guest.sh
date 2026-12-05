#!/usr/bin/env bash
# Start virland-proxy, the guest helper: a Wayland compositor socket for
# guest apps that forwards everything to virland-host on the Mac.
#
#   scripts/start-guest.sh [-v] [other virland-proxy options]
#
# Run scripts/guest-setup.sh first (once per boot). Then, in another shell:
#   source scripts/guest-env.sh
#   weston-simple-shm / vkcube --wsi wayland / es2gears_wayland / gtk4-demo ...
set -euo pipefail
REPO="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
PROXY="$REPO/guest/proxy/build/virland-proxy"

if ! lsmod | grep -q '^virland_drm '; then
    echo "[guest] the kernel module is not loaded: run scripts/guest-setup.sh first" >&2
    exit 1
fi
if [[ ! -x "$PROXY" ]]; then
    echo "[guest] building the guest helper and Vulkan driver (make guest-helper guest-icd)..."
    make -C "$REPO" guest-helper guest-icd
fi

export XDG_RUNTIME_DIR="${XDG_RUNTIME_DIR:-/run/user/$(id -u)}"
echo "[guest] Wayland socket: $XDG_RUNTIME_DIR/wayland-virland (apps: source scripts/guest-env.sh)"
exec "$PROXY" "$@"
