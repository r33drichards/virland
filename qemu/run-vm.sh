#!/bin/bash
# Boot a UTM-created aarch64 Linux VM on the patched QEMU (qemu/build.sh),
# outside UTM, with virland's devices attached.
#
#   qemu/run-vm.sh /path/to/Linux.utm [extra qemu args...]
#
# Uses UTM.app's bundled libraries (virglrenderer, ANGLE, epoxy, spice, glib),
# the VM bundle's disk, EFI variables, MAC address, memory size and CPU count,
# user-mode networking with SSH forwarded to 127.0.0.1:$SSH_PORT, and a
# headless SPICE server with gl=es (which is what brings up ANGLE/virgl on
# macOS). The VM has no display of its own: guest windows appear on the Mac
# through virland-host (scripts/start-host.sh).
#
# virland's devices, all under $VIRLAND_DIR (default /tmp/virland, the
# default of scripts/start-host.sh too):
#   vgpu_shm.bin     256 MiB shared memory, exposed to the guest as an nvdimm
#   vgpu_ctrl.sock   control channel: virtio-serial port org.vgpu.ctrl.0
#   export.sock      virtio-gpu-gl IOSurface export (guest GL through virgl)
#   run/             QEMU monitor socket, SPICE socket, serial.log
#
# Env: VIRLAND_DIR, SSH_PORT (2222), SMP / MEM (default: the VM's settings),
#      ANGLE_DEFAULT_PLATFORM (metal; "gl" for ANGLE's OpenGL backend),
#      UTM_APP (/Applications/UTM.app).
# The VM must not be running in UTM at the same time (same disk image).
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
UTM="${UTM_APP:-/Applications/UTM.app}/Contents"
QEMU="$HERE/build/out/qemu-system-aarch64"
[ -x "$QEMU" ] || { echo "qemu-system-aarch64 not built: run 'make qemu' first" >&2; exit 1; }

VM="${1:-${VM:-}}"
[ -n "$VM" ] || { echo "usage: $0 /path/to/Linux.utm [extra qemu args...]" >&2; exit 2; }
[ $# -gt 0 ] && shift
CFG="$VM/config.plist"
[ -f "$CFG" ] || { echo "$VM is not a UTM VM bundle (no config.plist)" >&2; exit 1; }
[ "$(plutil -extract System.Architecture raw "$CFG" 2>/dev/null)" = aarch64 ] ||
    { echo "$VM: only aarch64 VMs are supported" >&2; exit 1; }

DIR="${VIRLAND_DIR:-/tmp/virland}"
RUN_DIR="$DIR/run"
SSH_PORT="${SSH_PORT:-2222}"
mkdir -p "$RUN_DIR"
[ -f "$DIR/vgpu_shm.bin" ] || truncate -s 256M "$DIR/vgpu_shm.bin"
rm -f "$DIR/vgpu_ctrl.sock" "$DIR/export.sock"

# first disk image of the bundle
DISK=
for i in 0 1 2 3 4 5 6 7; do
    t=$(plutil -extract "Drive.$i.ImageType" raw "$CFG" 2>/dev/null) || break
    if [ "$t" = Disk ]; then
        DISK="$VM/Data/$(plutil -extract "Drive.$i.ImageName" raw "$CFG")"
        break
    fi
done
[ -f "$DISK" ] || { echo "$VM: no disk image found" >&2; exit 1; }
MAC=$(plutil -extract Network.0.MacAddress raw "$CFG")
MEM="${MEM:-$(plutil -extract System.MemorySize raw "$CFG" 2>/dev/null || echo 4096)}"
SMP="${SMP:-$(plutil -extract System.CPUCount raw "$CFG" 2>/dev/null || echo 0)}"
[ "$SMP" -gt 0 ] 2>/dev/null || SMP=4

echo "[vm] $VM: ${MEM} MiB, $SMP CPUs; SSH on 127.0.0.1:$SSH_PORT; virland files in $DIR"

# epoxy dlopen()s "EGL.framework/Versions/Current/EGL": resolve it in UTM.app
export DYLD_FRAMEWORK_PATH="$UTM/Frameworks"
# ANGLE backend, as UTM sets it (its default renderer is ANGLE on Metal;
# unset, ANGLE falls back to its OpenGL backend)
export ANGLE_DEFAULT_PLATFORM="${ANGLE_DEFAULT_PLATFORM:-metal}"
exec "$QEMU" \
    -L "$UTM/Resources/qemu" \
    -name virland \
    -M virt,gic-version=3,nvdimm=on -accel hvf -cpu host \
    -smp "$SMP" -m "$MEM",slots=2,maxmem=$((MEM + 4096))M \
    -nodefaults -no-user-config \
    -drive if=pflash,format=raw,unit=0,file="$UTM/Resources/qemu/edk2-aarch64-code.fd",readonly=on \
    -drive if=pflash,format=qcow2,unit=1,file="$VM/Data/efi_vars.fd" \
    -device virtio-net-pci,addr=0x1,mac="$MAC",netdev=net0 \
    -netdev user,id=net0,hostfwd=tcp:127.0.0.1:"$SSH_PORT"-:22 \
    -device virtio-gpu-gl-pci,addr=0x2,iosurface-export="$DIR/export.sock" \
    -spice unix=on,addr="$RUN_DIR/spice.sock",disable-ticketing=on,image-compression=off,playback-compression=off,streaming-video=off,gl=es \
    -device virtio-blk-pci,drive=disk0 \
    -drive if=none,id=disk0,file="$DISK",format=qcow2,discard=unmap,detect-zeroes=unmap \
    -device virtio-rng-pci \
    -device qemu-xhci -device usb-kbd -device usb-tablet \
    -monitor unix:"$RUN_DIR/monitor.sock",server=on,wait=off \
    -serial file:"$RUN_DIR/serial.log" \
    -display none \
    -object memory-backend-file,id=vgpu_shm,share=on,mem-path="$DIR/vgpu_shm.bin",size=256M \
    -device nvdimm,id=nv0,memdev=vgpu_shm \
    -device virtio-serial-pci \
    -chardev socket,id=vgpu_ctrl,path="$DIR/vgpu_ctrl.sock",server=on,wait=off \
    -device virtserialport,chardev=vgpu_ctrl,name=org.vgpu.ctrl.0 \
    "$@"
