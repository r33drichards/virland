#!/usr/bin/env bash
# Start virland-host, the macOS side: it shows guest windows as native windows
# and runs guest GPU work on Metal.
#
#   scripts/start-host.sh [-v] [other virland-host options]
#       VM booted with scripts/start-vm.sh (patched QEMU). Files in
#       $VIRLAND_DIR (default /tmp/virland), guest GL through virgl enabled.
#
#   scripts/start-host.sh --utm [-v] [...]
#       VM run by UTM itself, with the extra QEMU arguments printed below.
#       Files in UTM's App Group container; no virgl (UTM's QEMU lacks the
#       export patch), so guest GL falls back to software rendering.
#
# Builds the host app first if it isn't built. Stop it with Ctrl-C.
set -euo pipefail
REPO="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"

UTM_MODE=0
if [[ "${1:-}" == "--utm" ]]; then
    UTM_MODE=1
    shift
fi

if (( UTM_MODE )); then
    # UTM's sandboxed QEMUHelper runs in this directory, so relative paths in
    # its QEMU arguments land here
    DIR="$HOME/Library/Group Containers/WDNLXAD4W8.com.utmapp.UTM"
    [[ -d "$DIR" ]] || { echo "UTM's container $DIR not found: is UTM installed and run once?" >&2; exit 1; }
else
    DIR="${VIRLAND_DIR:-/tmp/virland}"
    mkdir -p "$DIR"
fi
SHM="$DIR/vgpu_shm.bin"
[[ -f "$SHM" ]] || truncate -s 256M "$SHM"

BIN="$REPO/host/.build/release/virland-host"
if [[ ! -x "$BIN" ]]; then
    echo "[host] building virland-host (make host)..."
    make -C "$REPO" host
fi

ARGS=(--shm "$SHM" --shm-size-mb 256 --connect-unix "$DIR/vgpu_ctrl.sock")
if (( UTM_MODE )); then
    cat <<'ARGS'
In UTM: VM -> Edit -> QEMU -> Arguments, add (adjust -m to the VM's memory):
  -M virt,gic-version=3,nvdimm=on
  -m 4096,slots=2,maxmem=8G
  -object memory-backend-file,id=vgpu_shm,share=on,mem-path=vgpu_shm.bin,size=256M
  -device nvdimm,id=nv0,memdev=vgpu_shm
  -chardev socket,id=vgpu_ctrl,path=vgpu_ctrl.sock,server=on,wait=off
  -device virtserialport,chardev=vgpu_ctrl,name=org.vgpu.ctrl.0
ARGS
else
    ARGS+=(--virgl-export "$DIR/export.sock")
fi

echo "[host] waiting for the VM on $DIR/vgpu_ctrl.sock (start it before or after this)"
exec "$BIN" "${ARGS[@]}" "$@"
