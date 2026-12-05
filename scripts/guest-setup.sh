#!/usr/bin/env bash
# Guest setup, in the Linux VM: load virland's kernel module and give the
# current user access to the devices virland uses. Run once per boot.
#
#   scripts/guest-setup.sh          load the module (build it first if needed)
#   scripts/guest-setup.sh --deps   also install the build dependencies (apt)
#
# Installs a udev rule (/etc/udev/rules.d/70-virland.rules) that makes the
# DRM render nodes and the virland control port accessible to everyone: fine
# for a test VM, not for a shared machine.
set -euo pipefail
REPO="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
KO="$REPO/guest/kernel/vgpu_drm/virland_drm.ko"

if [[ "${1:-}" == "--deps" ]]; then
    sudo apt-get update
    sudo apt-get install -y build-essential cmake pkg-config "linux-headers-$(uname -r)" \
        libwayland-dev wayland-protocols libdrm-dev libegl-dev libgles-dev \
        mesa-vulkan-drivers mesa-utils vulkan-tools
fi

if [[ ! -f "$KO" || "$KO" -ot "$REPO/guest/kernel/vgpu_drm/vgpu_drm.c" ]]; then
    echo "[setup] building the kernel module (make guest-kernel)..."
    make -C "$REPO" guest-kernel
fi

# an older build of the module was called vgpu_drm
if lsmod | grep -q '^vgpu_drm '; then
    sudo rmmod vgpu_drm
fi
if ! lsmod | grep -q '^virland_drm '; then
    echo "[setup] loading $KO"
    sudo insmod "$KO"
    sleep 0.5
fi

RULE=/etc/udev/rules.d/70-virland.rules
if [[ ! -f "$RULE" ]]; then
    echo "[setup] installing $RULE"
    sudo tee "$RULE" > /dev/null <<'RULES'
# virland (test VMs only): DRM render nodes and the control port for everyone
SUBSYSTEM=="drm", KERNEL=="renderD*", MODE="0666"
SUBSYSTEM=="virtio-ports", ATTR{name}=="org.vgpu.ctrl.0", MODE="0666"
RULES
    sudo udevadm control --reload
fi
sudo udevadm trigger --subsystem-match=drm --subsystem-match=virtio-ports
sudo udevadm settle

ok=1
NODE=/dev/dri/by-path/platform-vgpu_drm_nvdimm-render
if [[ -e "$NODE" ]]; then
    echo "[setup] virland render node: $(readlink -f "$NODE")"
else
    echo "[setup] virland render node missing: see 'sudo dmesg | grep vgpu_drm'" >&2
    echo "        (the VM needs the shared memory nvdimm: start it with scripts/start-vm.sh," >&2
    echo "         or add the QEMU arguments printed by 'scripts/start-host.sh --utm' in UTM)" >&2
    ok=0
fi
if [[ -e /dev/virtio-ports/org.vgpu.ctrl.0 ]]; then
    echo "[setup] control port: /dev/virtio-ports/org.vgpu.ctrl.0"
else
    echo "[setup] control port /dev/virtio-ports/org.vgpu.ctrl.0 missing (QEMU arguments?)" >&2
    ok=0
fi
for d in /dev/dri/renderD* /dev/virtio-ports/org.vgpu.ctrl.0; do
    [[ -e "$d" && ! -r "$d" ]] && { echo "[setup] $d is not readable yet" >&2; ok=0; }
done
(( ok )) && echo "[setup] done; now run scripts/start-guest.sh"
(( ok ))
