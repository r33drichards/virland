# virland

Run Linux GUI apps in a VM on an Apple Silicon Mac and get them as **native
macOS windows**, drawn by the Mac's GPU.

> **This project is a proof of concept, not production software.** And the code
> might be messy!!! It shows that the pieces fit together. But it is not secure,
> not complete and not stable. Expect crashes and missing features, and run it
> only in a test VM you don't mind breaking. See [Limitations](#limitations).

**virland** is a rootless Wayland compositor that lives on the Mac. Linux apps
in the VM talk Wayland to a small guest helper, which forwards the protocol to
the Mac, where each Linux window becomes an `NSWindow`. It does not include a
full desktop environment.

| Apps that draw with | are shown by | GPU work runs on |
|---|---|---|
| shared memory (`wl_shm`: most toolkits' software rendering) | sharing the pixels with the Mac | — (CPU) |
| Vulkan (vkcube, ANGLE/Chromium, GTK 4 Vulkan renderer, ...) | virland's guest Vulkan driver | the Mac's GPU, through Metal |
| OpenGL / GLES (Mesa's virgl driver) | QEMU's virtio-gpu, copied into an IOSurface | the Mac's GPU, through ANGLE on Metal |

## Unkernel on macOS

The experimental [Unkernel launcher](docs/unkernel.md) boots an ARM64 NixOS
guest with a WebAssembly Linux kernel. Its default mode opens guest Wayland
apps in individual Virland windows, with a terminal at startup. It also provides
the Computer Use MCP endpoint and loopback port forwards.

On Apple Silicon with a Nix ARM64 Linux builder, install the CLI and list your
instances.

```sh
nix profile add github:r33drichards/virland#virland
virland list
```

## Requirements

- An Apple Silicon Mac with [UTM](https://mac.getutm.app) **5.0.8** installed in
  `/Applications` (virland builds its QEMU against UTM's libraries), Xcode's
  command line tools, and Homebrew with
  `brew install glib pixman libslirp pkgconf ninja uv python@3.13 vulkan-headers`.
- An aarch64 Linux VM created in UTM (QEMU backend). Tested with Ubuntu 26.04
  (kernel 7.0, Mesa 26.0). The VM needs this repository too (git clone or copy
  it, e.g. to `~/virland`).

## Quick start

**1. Build (on the Mac)** — the host app, and QEMU with virland's patch:

```bash
make host        # host/.build/release/virland-host
make qemu        # qemu/build/out/qemu-system-aarch64 (fetches UTM's QEMU source; ~3 min)
```

**2. Start the VM and the host app (on the Mac)** — quit the VM in UTM
first; virland boots the same VM bundle on its own QEMU:

```bash
scripts/start-vm.sh "/path/to/Linux.utm"     # SSH: ssh -p 2222 <user>@127.0.0.1
```

and in a second terminal:

```bash
scripts/start-host.sh -v
```

**3. Build and set up the guest (in the VM)**:

```bash
scripts/guest-setup.sh --deps    # first time: install build dependencies
make guest                       # kernel module, guest helper, Vulkan driver
scripts/guest-setup.sh           # once per boot: load the kernel module
```

**4. Start the guest helper (in the VM)**:

```bash
scripts/start-guest.sh -v
```

**5. Run apps (in the VM, another shell)**:

```bash
source scripts/guest-env.sh
weston-simple-shm                       # shared memory
vkcube --wsi wayland                    # Vulkan
es2gears_wayland                        # OpenGL ES (virgl)
gtk4-widget-factory                     # GTK 4
```

Each app opens as a separate macOS window. Resize, move and close them like
any Mac window; keyboard and pointer input go to the guest app.

| Script | Runs on | Does |
|---|---|---|
| `make host` / `make qemu` | Mac | build `virland-host` / the patched QEMU |
| `make guest` (`guest-kernel`, `guest-helper`, `guest-icd`) | VM | build the kernel module, guest helper and Vulkan driver |
| `scripts/start-vm.sh <vm.utm>` | Mac | boot a UTM VM on the patched QEMU with virland's devices |
| `scripts/start-host.sh` | Mac | start `virland-host` (builds it if needed) |
| `scripts/guest-setup.sh` | VM | load `virland_drm.ko`, set device permissions (`--deps`: install build dependencies) |
| `scripts/start-guest.sh` | VM | start `virland-proxy`, the guest helper |
| `source scripts/guest-env.sh` | VM | point apps at virland (`WAYLAND_DISPLAY`, `VK_ICD_FILENAMES`) |

Prefer to keep the VM in UTM? [docs/utm_setup.md](docs/utm_setup.md) adds
virland's devices through UTM's QEMU arguments instead; everything but the
OpenGL path works there.

### Tips

- **Chromium**: run it on Vulkan, with the render node of virland's kernel
  module:
  `chromium --ozone-platform=wayland --use-angle=vulkan --enable-features=VulkanFromANGLE,DefaultANGLEVulkan --render-node-override=/dev/dri/by-path/platform-vgpu_drm_nvdimm-render`
  (with `guest-env.sh` sourced). Its GL path can't use virgl
  ([why](docs/virgl_gl_path.md#how-a-client-ends-up-on-virgl)).
- **Over SSH**, `guest-env.sh` also sets `GDK_DEBUG=no-portals` and disables
  libdecor's GTK plugin: without a desktop session, GTK 4 and libdecor apps
  otherwise wait minutes for D-Bus services before they draw.
- GTK 4 picks its renderer itself; `GSK_RENDERER=vulkan` or `GSK_RENDERER=gl`
  forces one.

## How it works

```
 Linux VM                                       │  macOS
                                                │
 app ── Wayland ──▶ virland-proxy ═══ virtio-serial port ═══▶ virland-host
  │                  (guest helper)             │             (Wayland compositor:
  │ wl_shm pixels ──▶ copied into ─┐            │              one NSWindow +
  │                                ▼            │              CAMetalLayer per toplevel)
  │                 shared memory (256 MiB nvdimm) ◀─ Metal ◀─────┐
  │                  ▲ buffers, command ring    │                 │
  │ Vulkan calls ── libvulkan_virland ──────────┼── KosmicKrisp / MoltenVK
  │                                             │                 ▲ IOSurface
  └ OpenGL ── Mesa virgl ── virtio-gpu ─────────┼─▶ QEMU (virglrenderer, ANGLE on Metal)
```

**Two channels connect guest and Mac.** A **virtio-serial port**
(`org.vgpu.ctrl.0`, a Unix socket on the Mac) carries the Wayland protocol,
GPU doorbells and fence completions. A **256 MiB shared memory region**, a
file on the Mac mapped into the guest as an ACPI nvdimm, carries everything
large: a command ring and a pool of buffers. On the Mac, that pool is wrapped
as Metal buffers without copying (`makeBuffer(bytesNoCopy:)`); in the guest,
the kernel module `virland_drm.ko` manages it as a DRM device (a render node,
buffer objects, dma-bufs).

**virland-proxy** (the guest helper) is the Wayland server that apps connect
to (`$XDG_RUNTIME_DIR/wayland-virland`). It forwards the protocol bytes as
they are, and rewrites what can't cross the VM boundary: file descriptors.
- A **`wl_shm` pool** is copied, by damaged region, into a buffer in the
  shared pool, and the host reads it in place.
- A **dma-buf** from `virland_drm` already lives in the shared pool, or is a
  Metal texture on the host; the proxy sends its id.
- A **dma-buf from Mesa's virgl driver** is a virtio-gpu resource; the proxy
  sends its resource id.

**virland-host** is a single macOS process: the Wayland compositor (windows,
input, `xdg_shell`, `linux-dmabuf`, ...) and the GPU host share one
`MTLDevice`. Each surface commit is presented into its window's
`CAMetalLayer`; frame callbacks follow the GPU.

**Vulkan.** `libvulkan_virland.so` is a Vulkan driver (ICD) in the guest that
serializes Vulkan calls to the host (through the proxy), where they run on
KosmicKrisp (Mesa's Vulkan on Metal) or MoltenVK. Memory lives in the shared
pool (`VK_EXT_external_memory_host`), and swapchain images are Metal textures
presented straight into the window.

**OpenGL.** Mesa's virgl driver renders through QEMU's virtio-gpu, whose
virglrenderer runs on ANGLE on Metal inside QEMU. virland's QEMU patch lets
the host app ask QEMU, per frame, to copy a resource into an IOSurface it can
display; Metal events keep that asynchronous on both sides. Details:
[docs/virgl_gl_path.md](docs/virgl_gl_path.md) and
[qemu/README.md](qemu/README.md).

## Repository

| Path | What |
|---|---|
| `host/` | `virland-host`, the macOS app (Swift; Vulkan engine in C++) |
| `guest/proxy/` | `virland-proxy`, the guest helper |
| `guest/kernel/vgpu_drm/` | `virland_drm.ko`, the guest kernel module (DRM driver `vgpu_drm`) |
| `guest/icd/` | `libvulkan_virland.so`, the guest Vulkan driver |
| `guest/tests/` | test clients (`dmabuf_client`, `virgl_fresh`) |
| `common/` | wire protocols shared by host and guest |
| `qemu/` | the QEMU patch, its build script and tests |
| `scripts/` | the scripts above |
| `docs/` | [UTM setup](docs/utm_setup.md), [OpenGL through virgl](docs/virgl_gl_path.md) |

Internal names (protocol, devices, environment variables) still say `vgpu`, the
project's former name.

## Limitations

- **Security**: guest windows are global IOSurfaces any local process can look
  up; the guest's DRM render nodes and control port are opened to all guest
  users; the host trusts everything the guest sends.
- **Coverage**: one seat, a subset of Wayland protocols, a subset of Vulkan
  (1.2 core plus what ANGLE, Chromium and Skia use). No clipboard or drag and
  drop between guest and Mac.
- **OpenGL**: every frame is a whole-buffer GPU copy in QEMU; it needs the VM
  on virland's QEMU, built against one UTM release (5.0.8).
- Tested on one machine (M3 Pro, macOS 27, Ubuntu 26.04 guest).
