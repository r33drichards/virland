# UTM / QEMU Setup & Verification Guide (`vgpu-wayland`)

This guide walks through configuring **UTM (QEMU backend)** on Apple Silicon macOS with `ivshmem-plain` and `virtio-serial-pci`, building all components, and verifying both **Milestone 1 (`wl_shm`)** and **Milestone 2 (`dma-buf` + Metal `MTLTexture`)**.

---

## 1. Architecture Summary

- **Shared Memory Data Plane (`ivshmem-plain`, 256 MiB)**:
  - `0x00000000 .. 0x00000FFF` (4 KiB): `struct vgpu_shm_header` with cache-line-separated lock-free SPSC ring indices (`cmd_head`, `cmd_tail`, `last_completed_fence`).
  - `0x00004000 .. 0x00403FFF` (4 MiB, 16 KiB aligned): GPU Command Ring (`65,536 x 64-byte` `struct vgpu_cmd` slots).
  - `0x00404000 .. 0x0FFFFFFF` (~252 MiB, 16 KiB aligned): Direct Buffer Pool managed by `vgpu_drm.ko` (`drm_mm`) and wrapped zero-copy by macOS `VgpuHost` via `MTLDevice.makeBuffer(bytesNoCopy:)`.
- **Control & Wayland Stream (`virtio-serial-pci` or TCP)**:
  - Multiplexes `VGPU_MSG_GPU_DOORBELL`, `VGPU_MSG_GPU_FENCE_COMPLETE`, and `VGPU_MSG_WAYLAND_WIRE` (raw Wayland bytes + `OOB_SHM_DIRECT_REF` / `OOB_DMABUF_HOST_REF` / `OOB_INLINE_BLOB`).
- **Single-Process macOS Host (`VgpuHost`)**:
  - Combines the Metal GPU Host (`MTLTexture` registry + `MTLSharedEvent` fences) and Rootless Wayland Compositor (`NSWindow` + `CAMetalLayer`) in one native process sharing one `MTLDevice`.

---

## 2. Prepare the Shared Memory File on macOS

> **Important for Sandboxed UTM:**
> UTM's `QEMUHelper.xpc` runs in its own App Sandbox (separate from `com.utmapp.UTM`) and uses the shared App Group directory **`~/Library/Group Containers/WDNLXAD4W8.com.utmapp.UTM`** as its working directory (this is where UTM creates its `.spice` sockets).
> Because `QEMUHelper`'s working directory is already that Group Container, passing **relative filenames** (`vgpu_shm.bin` and `vgpu_ctrl.sock`) in UTM's QEMU Arguments avoids both sandbox permission errors and space-escaping issues:

```bash
VGPU_DIR="$HOME/Library/Group Containers/WDNLXAD4W8.com.utmapp.UTM"
truncate -s 268435456 "$VGPU_DIR/vgpu_shm.bin"
```

*(If running standalone QEMU outside the App Sandbox, `/tmp/vgpu` with absolute paths also works.)*

---

## 3. Configure UTM QEMU Arguments

> **Note on macOS QEMU & `ivshmem-plain`:**
> Upstream QEMU disables `ivshmem-plain` on macOS/Darwin (`CONFIG_EVENTFD` is Linux-only), so stock macOS UTM and Homebrew QEMU do not compile `ivshmem-plain`. Instead, QEMU's built-in **ACPI `nvdimm`** exposes the exact same `memory-backend-file` (`share=on`, zero-copy RAM) to Linux without modifying UTM or QEMU. `vgpu_drm.ko` automatically supports **both** `ivshmem-plain` (when present) and `nvdimm` (`Persistent Memory`).

1. Shut down the Linux VM in UTM.
2. Right-click the VM -> **Edit** -> **QEMU** -> **QEMU Arguments**.
3. Add these argument lines (adjust `4096` to match your VM's configured RAM in MiB):

```bash
-M virt,gic-version=3,nvdimm=on
-m 4096,slots=2,maxmem=8G
-object memory-backend-file,id=vgpu_shm,share=on,mem-path=vgpu_shm.bin,size=256M
-device nvdimm,id=nv0,memdev=vgpu_shm
-chardev socket,id=vgpu_ctrl,path=vgpu_ctrl.sock,server=on,wait=off
-device virtserialport,chardev=vgpu_ctrl,name=org.vgpu.ctrl.0
```

> **Note:** UTM already adds `-device virtio-serial` automatically for SPICE/guest-agent. Only add `-device virtio-serial-pci` if your VM has SPICE and QEMU Guest Agent disabled.

4. Save and boot the Linux VM.

---

## 4. Build Host & Guest Components

### On macOS Host
```bash
make host
```
This builds `host/.build/release/VgpuHost`.

### Inside Linux Guest (`aarch64`)
Ensure kernel headers, CMake, Wayland dev headers, and `weston` (for Milestone 1 testing) are installed:
```bash
sudo apt-get update
sudo apt-get install -y build-essential cmake pkg-config linux-headers-$(uname -r) \
    libwayland-dev wayland-protocols weston
```
Build all guest artifacts (`vgpu_drm.ko`, `vgpu-wayland-proxy`, `dmabuf_client`):
```bash
make guest
```

---

## 5. Verification

### Step A: Load `vgpu_drm.ko` in Guest
```bash
sudo insmod guest/kernel/vgpu_drm/vgpu_drm.ko
dmesg | tail -n 10
ls -la /dev/dri/renderD* /dev/virtio-ports/org.vgpu.ctrl.0
```
Expected `dmesg` output:
```text
vgpu_drm registered: BAR2 phys=0x..., size=256 MiB (WB), pool=251 MiB, renderD128
```
*(If `virtio-gpu` is also enabled, `vgpu_drm` registers as `renderD129` and is automatically discovered by `vgpu-wayland-proxy` and `dmabuf_client`.)*

### Step B: Start `VgpuHost` on macOS
```bash
chmod +x scripts/run_host.sh
./scripts/run_host.sh -v
```
*(Or TCP fallback if not using a Unix socket: `VGPU_CTRL_MODE=listen-tcp ./scripts/run_host.sh -v`)*

### Step C: Start `vgpu-wayland-proxy` in Guest
```bash
chmod +x scripts/run_guest.sh
./scripts/run_guest.sh -v
```
*(Or TCP fallback: `./scripts/run_guest.sh --tcp 192.168.64.1:5900 -v`)*

---

### Milestone 1: `wl_shm` Zero-Copy Native macOS Window
In another terminal inside the Linux guest:
```bash
WAYLAND_DISPLAY=wayland-vgpu weston-simple-shm
```
Verify:
- A native macOS `NSWindow` opens displaying the animated concentric rings.
- Resizing the macOS window sends `xdg_toplevel.configure` and smoothly re-renders at the new dimensions.
- Clicking the macOS red close button sends `xdg_toplevel.close` and cleanly exits `weston-simple-shm`.
- Pixel data flows directly through the `ivshmem-plain` Direct Buffer Pool (`MTLBuffer(bytesNoCopy:)`) with zero pixel bytes sent over the control socket.

---

### Milestone 2: `dma-buf` -> Host `MTLTexture` Zero-Copy Metal Pipeline
In another terminal inside the Linux guest:
```bash
WAYLAND_DISPLAY=wayland-vgpu ./guest/tests/dmabuf_client/build/dmabuf_client
```
Verify:
- `dmabuf_client` allocates `VGPU_BO_HOST_GPU` via `vgpu_drm`, exports a real Linux kernel `dma-buf` FD (`DRM_IOCTL_PRIME_HANDLE_TO_FD`), submits `VGPU_CMD_CREATE_RESOURCE` and `VGPU_CMD_RENDER_TEST_PATTERN` to the `ivshmem` ring, and commits the `dma-buf` via `zwp_linux_dmabuf_v1`.
- `vgpu-wayland-proxy` resolves the `dma-buf` FD via `DRM_IOCTL_VGPU_GET_INFO` into `OOB_DMABUF_HOST_REF { host_resource_id }` and forwards it to `VgpuHost`.
- `VgpuHost` renders the animated rotating RGB triangle + gradient grid directly into the `MTLStorageModePrivate` `MTLTexture`, signals `MTLSharedEvent`, waits on that event in the presentation command buffer, and presents it in a native macOS `NSWindow` with **zero pixel bytes crossing the VM boundary**.
- Live window resizing recreates the host `MTLTexture` resources seamlessly; pressing `Esc` or closing the window exits cleanly.

---

### Phase 3: Host-Accelerated Vulkan via KosmicKrisp (Vulkan 1.4 on Apple Metal)

`VgpuHost` embeds a dynamic Vulkan engine (`CVgpuVulkan`) that loads **KosmicKrisp** (Mesa Vulkan 1.4 on Metal, auto-discovered from UTM or Homebrew) by default with automatic fallback to **MoltenVK**, sharing zero-copy `nvdimm` memory via `VK_EXT_external_memory_host` and zero-copy swapchain textures via `VK_EXT_external_memory_metal` (`MTLHeap.makeTexture(descriptor:offset:0)` -> `CAMetalLayer`).

Build the guest Vulkan ICD (`libvulkan_vgpu.so` + `vgpu_icd.json`):
```bash
make guest-icd
```

Verify with `vulkaninfo` and `vkcube`:
```bash
export XDG_RUNTIME_DIR=/run/user/$(id -u)
export WAYLAND_DISPLAY=wayland-9
export VK_ICD_FILENAMES=~/vgpu-wayland/guest/icd/build/vgpu_icd.json

vulkaninfo --summary
vkcube --wsi wayland
```

*(Override the host Vulkan backend anytime via `VGPU_VK_ICD=/path/to/icd` or `VgpuHost --vk-icd /path/to/icd`.)*
