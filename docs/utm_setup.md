# Running the VM in UTM

The [README](../README.md) boots the VM on virland's patched QEMU
(`scripts/start-vm.sh`). You can instead keep running it in UTM itself, by
adding a few QEMU arguments to the VM. Everything works the same except GL:
UTM's QEMU lacks virland's export patch, so guest OpenGL apps fall back to
Mesa's software renderer (llvmpipe). Shared-memory (`wl_shm`) apps, dma-buf
apps and Vulkan apps (through virland's driver) are unaffected.

## 1. Add the QEMU arguments

Shut the VM down, then in UTM: right-click the VM → **Edit** → **QEMU** →
**QEMU Arguments**, and add (set `-m` to the VM's memory in MiB):

```text
-M virt,gic-version=3,nvdimm=on
-m 4096,slots=2,maxmem=8G
-object memory-backend-file,id=vgpu_shm,share=on,mem-path=vgpu_shm.bin,size=256M
-device nvdimm,id=nv0,memdev=vgpu_shm
-chardev socket,id=vgpu_ctrl,path=vgpu_ctrl.sock,server=on,wait=off
-device virtserialport,chardev=vgpu_ctrl,name=org.vgpu.ctrl.0
```

- UTM's sandboxed `QEMUHelper` runs in UTM's App Group container
  (`~/Library/Group Containers/WDNLXAD4W8.com.utmapp.UTM`), so the relative
  paths `vgpu_shm.bin` and `vgpu_ctrl.sock` land there, without sandbox or
  quoting problems. `scripts/start-host.sh --utm` uses that directory and
  creates `vgpu_shm.bin` if it is missing; create it before the VM boots.
- Shared memory is an ACPI **nvdimm**: QEMU on macOS has no `ivshmem-plain`
  (it needs Linux's eventfd). The guest kernel module handles either.
- UTM already adds a `virtio-serial` device (for SPICE and the guest agent).
  If both are disabled in the VM, also add `-device virtio-serial-pci`.

## 2. Start

On the Mac:

```bash
make host
scripts/start-host.sh --utm -v
```

Boot the VM in UTM, then in the guest:

```bash
make guest                   # once
scripts/guest-setup.sh       # once per boot
scripts/start-guest.sh -v
```

and run apps from another guest shell after `source scripts/guest-env.sh`.

If the control port can't be a Unix socket, `virland-host --listen-tcp <port>`
and `virland-proxy --tcp <mac-ip>:<port>` use TCP instead (with
`-chardev`/`-device virtserialport` removed from the QEMU arguments).

## 3. Check each path

All from a guest shell with `source scripts/guest-env.sh`:

| Path | Command | Expect |
|---|---|---|
| `wl_shm` | `weston-simple-shm` | a native macOS window with the animated rings; resizing and the close button work |
| dma-buf (host-rendered) | `guest/tests/dmabuf_client/build/dmabuf_client` (`make guest-tests`) | a window with a rotating RGB triangle, rendered by Metal straight into the buffer |
| Vulkan | `vulkaninfo --summary`, `vkcube --wsi wayland` | the Mac's GPU listed as "... (virland)"; a spinning cube |

`virland-host` loads KosmicKrisp (Mesa's Vulkan on Metal, found in UTM.app or
Homebrew) and falls back to MoltenVK; `--vk-icd <path>` or `VGPU_VK_ICD`
overrides it.
