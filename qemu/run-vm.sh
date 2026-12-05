#!/bin/bash
# Boot a UTM-created aarch64 VM on this QEMU build, outside UTM.
# Uses UTM.app's bundled libraries (virglrenderer, ANGLE, epoxy, spice, glib),
# user-mode networking with SSH forwarded to 127.0.0.1:$SSH_PORT, and a headless
# SPICE server with gl=es (which is what brings up ANGLE/virgl on macOS).
#
#   VM=/path/to/Foo.utm RUN_DIR=/tmp/run qemu/run-vm.sh [extra qemu args...]
#
# Env: VM (required), RUN_DIR (sockets/logs, default qemu/build/run),
#      SSH_PORT (2222), SMP (4), MEM (4096), EXPORT_SOCK (enables IOSurface export),
#      ANGLE_DEFAULT_PLATFORM (metal; "gl" for ANGLE's OpenGL backend),
#      VGPU_DIR (adds the vgpu-wayland devices: nvdimm shared memory
#      $VGPU_DIR/vgpu_shm.bin and the org.vgpu.ctrl.0 port at
#      $VGPU_DIR/vgpu_ctrl.sock, as in docs/utm_setup.md).
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
UTM="${UTM_APP:-/Applications/UTM.app}/Contents"
QEMU="$HERE/build/out/qemu-system-aarch64"
[ -x "$QEMU" ] || { echo "run qemu/build.sh first" >&2; exit 1; }
: "${VM:?set VM=/path/to/vm.utm}"
RUN_DIR="${RUN_DIR:-$HERE/build/run}"
SSH_PORT="${SSH_PORT:-2222}"
mkdir -p "$RUN_DIR"

CFG="$VM/config.plist"
MAC=$(plutil -extract Network.0.MacAddress raw "$CFG")
DISK="$VM/Data/$(plutil -extract Drive.0.ImageName raw "$CFG")"

GPU="virtio-gpu-gl-pci,addr=0x2"
if [ -n "${EXPORT_SOCK:-}" ]; then
    GPU="$GPU,iosurface-export=$EXPORT_SOCK"
fi

MACHINE="virt,gic-version=3"
MEMARG="${MEM:-4096}"
VGPU_ARGS=()
if [ -n "${VGPU_DIR:-}" ]; then
    mkdir -p "$VGPU_DIR"
    [ -f "$VGPU_DIR/vgpu_shm.bin" ] || truncate -s 256M "$VGPU_DIR/vgpu_shm.bin"
    MACHINE="$MACHINE,nvdimm=on"
    MEMARG="$MEMARG,slots=2,maxmem=8G"
    VGPU_ARGS=(
        -object memory-backend-file,id=vgpu_shm,share=on,mem-path="$VGPU_DIR/vgpu_shm.bin",size=256M
        -device nvdimm,id=nv0,memdev=vgpu_shm
        -device virtio-serial-pci
        -chardev socket,id=vgpu_ctrl,path="$VGPU_DIR/vgpu_ctrl.sock",server=on,wait=off
        -device virtserialport,chardev=vgpu_ctrl,name=org.vgpu.ctrl.0
    )
fi

# epoxy dlopen()s "EGL.framework/Versions/Current/EGL": resolve it in UTM.app
export DYLD_FRAMEWORK_PATH="$UTM/Frameworks"
# ANGLE backend, as UTM sets it (its default renderer is ANGLE on Metal;
# unset, ANGLE falls back to its OpenGL backend)
export ANGLE_DEFAULT_PLATFORM="${ANGLE_DEFAULT_PLATFORM:-metal}"
exec "$QEMU" \
    -L "$UTM/Resources/qemu" \
    -name vgpu-test \
    -M "$MACHINE" -accel hvf -cpu host \
    -smp "${SMP:-4}" -m "$MEMARG" \
    -nodefaults -no-user-config \
    -drive if=pflash,format=raw,unit=0,file="$UTM/Resources/qemu/edk2-aarch64-code.fd",readonly=on \
    -drive if=pflash,format=qcow2,unit=1,file="$VM/Data/efi_vars.fd" \
    -device virtio-net-pci,addr=0x1,mac="$MAC",netdev=net0 \
    -netdev user,id=net0,hostfwd=tcp:127.0.0.1:"$SSH_PORT"-:22 \
    -device "$GPU" \
    -spice unix=on,addr="$RUN_DIR/spice.sock",disable-ticketing=on,image-compression=off,playback-compression=off,streaming-video=off,gl=es \
    -device virtio-blk-pci,drive=disk0 \
    -drive if=none,id=disk0,file="$DISK",format=qcow2,discard=unmap,detect-zeroes=unmap \
    -device virtio-rng-pci \
    -device qemu-xhci -device usb-kbd -device usb-tablet \
    -monitor unix:"$RUN_DIR/monitor.sock",server=on,wait=off \
    -serial file:"$RUN_DIR/serial.log" \
    -display none \
    ${VGPU_ARGS[@]+"${VGPU_ARGS[@]}"} \
    "$@"
