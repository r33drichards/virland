# GL clients through virgl (experimental)

Guest OpenGL / GLES clients can render on the host GPU with Mesa's **virgl**
driver (virtio-gpu-gl in QEMU), while their windows are still composited
rootless by VgpuHost. This needs QEMU with the patch in [`qemu/`](../qemu/README.md),
which can copy a virgl resource into an IOSurface on request; `qemu/build.sh`
builds it on top of the installed UTM.app.

```
GL client ─ Mesa virgl ─▶ virtio-gpu resource (rendered by QEMU/virglrenderer/ANGLE)
    │ wl_buffer (dma-buf)
proxy: PRIME import on the virtio-gpu node → res_id (once per buffer)
    │ OOB dmabuf ref, flags = VGPU_DMABUF_REF_VIRGL
VgpuHost: on commit, EXPORT res_id ─unix socket─▶ QEMU drains its virtio-gpu
          queue, copies into an IOSurface, replies when the copy is done
          sample the IOSurface as an MTLTexture ─▶ window's CAMetalLayer
```

Nobody waits for the GPU on a thread that serves anything else:

- the **proxy** forwards commits as they come: the client submitted the frame
  before committing it, and QEMU drains its virtio-gpu control queue before
  copying, so the copy is ordered after the rendering on the host GPU;
- **QEMU** fences the copy with an `MTLSharedEvent` and replies from its
  listener; its main loop spends ~0.1 ms per export;
- **VgpuHost** writes the request and returns; the reply (in request order)
  arrives on the main queue, and the present, which can wait in
  `-[CAMetalLayer nextDrawable]`, runs on the window's own serial queue,
  except during live resize (`presentsWithTransaction`), where it must stay
  on the main thread.

## How a client ends up on virgl

With `--virgl-export`, VgpuHost advertises `zwp_linux_dmabuf_v1` **v4** and
answers `get_default_feedback` / `get_surface_feedback` with one tranche
(XRGB/ARGB/XBGR/ABGR8888, LINEAR or implicit modifier). The device ids it
sends are placeholders: the proxy rewrites `main_device` and
`tranche_target_device` to the guest's virtio-gpu render node. Mesa's
Wayland EGL platform opens that node and loads the virgl driver. Without
`--virgl-export` the global stays at v3 and nothing changes.

The proxy tries `vgpu_drm` first for every dma-buf (it refuses foreign
buffers), then the virtio-gpu node. The guest Vulkan ICD binds v3 and keeps
its own path.

With virtio-gpu-gl the virtio-gpu device has a render node of its own,
created at boot, so it takes `renderD128` and `vgpu_drm` (loaded later)
becomes `renderD129`. Anything that named `vgpu_drm` by number must use its
stable path instead, e.g. Chromium on ANGLE-Vulkan through the guest ICD:

```bash
VK_ICD_FILENAMES=~/vgpu-wayland/guest/icd/build/vgpu_icd.json chromium \
    --ozone-platform=wayland --use-angle=vulkan \
    --enable-features=VulkanFromANGLE,DefaultANGLEVulkan \
    --render-node-override=/dev/dri/by-path/platform-vgpu_drm_nvdimm-render
```

Chromium cannot use virgl itself: its GPU process needs an ES 3.0 context
from ANGLE, and ANGLE caps virgl at ES 2.0 because virgl (on UTM's
ANGLE-Metal virglrenderer) reports `GL_MAX_SAMPLES` = 1, below ES 3.0's 4.

## Running

QEMU must be the patched build with `iosurface-export` set and the usual vgpu
devices (nvdimm + `org.vgpu.ctrl.0`):

```bash
qemu/build.sh
VM=/path/to/vm.utm RUN_DIR=/tmp/vgx EXPORT_SOCK=/tmp/vgx/export.sock VGPU_DIR=/tmp/vgpu qemu/run-vm.sh
```

Host:

```bash
host/.build/release/VgpuHost --shm /tmp/vgpu/vgpu_shm.bin \
    --connect-unix /tmp/vgpu/vgpu_ctrl.sock --virgl-export /tmp/vgx/export.sock
```

Guest: start the proxy as usual (`scripts/run_guest.sh`). It logs
`[virgl] virtio-gpu render node at ...` when it found the node. Then for
example `WAYLAND_DISPLAY=wayland-vgpu es2gears_wayland`, or
`GSK_RENDERER=gl gtk4-widget-factory`.

QEMU must run ANGLE on Metal, as UTM does (`ANGLE_DEFAULT_PLATFORM=metal`,
set by `run-vm.sh`); on ANGLE's OpenGL backend the copy falls back to a
blocking `glFinish`.

## Measured (M3 Pro, Ubuntu 26.04 guest, Mesa 26.0.8, ANGLE on Metal)

| client | buffer | result |
|---|---|---|
| guest/tests/virgl_fresh | 512×512, 200 blended quads/frame | every frame fresh (4×600 frames, with and without vsync); 98–118 FPS |
| es2gears_wayland | 300×300 | 116 FPS |
| gtk4-widget-factory, GSK `gl` | 3080×1790 | correct; copy submit→done ≈1.1 ms, export round trip ≈1.4 ms |
| vkcube (guest ICD) | — | unchanged (binds dmabuf v3) |

QEMU main loop: ≈0.08–0.14 ms per export (was ≈0.95 ms in `glFinish`).
VgpuHost main thread: ≈97% idle under a 120 FPS GL client; with presents on
the main thread (`VGPU_PRESENT_ON_MAIN=1`) it spent ≈60% of its time
blocked in `nextDrawable` and export round trips averaged 5.6 ms instead of
1.9 ms, at the same frame rate.

### Freshness test

`guest/tests/virgl_fresh` renders heavy frames and writes the frame number
last, into the top-left pixel; `VgpuHost` with `VGPU_VIRGL_PROBE=1` reads
that pixel back through Metal after each export and logs it, and the
sequence must read 0, 1, 2, ... Neither negative control (QEMU with
`VGX_NO_DRAIN=1`, or `VGX_NO_WAIT=1`, which replies before the copy is
done) produced a stale frame here: the commit already travels through
QEMU's main loop after the guest's GPU submission, and Metal reads of the
IOSurface were never seen to overtake ANGLE's write. The drain and the
completion event stay because they are what the APIs guarantee; together
they cost ≈1 ms of latency per frame, not main-loop time.

Mesa re-creates its wl_buffers once after the first surface feedback, as
it does with other compositors, and then reuses them.

## Limitations

- Every frame is a whole-buffer GPU copy in QEMU (damage is ignored).
- Frame callbacks fire when VgpuHost's present command buffer completes, not
  at display time, so a client can render faster than it is shown; the
  wl_shm and Vulkan paths still present on the main thread.
- IOSurfaces are global (`IOSurfaceLookup`); any local process can read them.
- One export client per QEMU.
- Over SSH, without a graphical session for that user, the user's
  `xdg-desktop-portal` cannot start its GTK/GNOME backends (each try waits
  for a 25 s D-Bus timeout). GTK 4 asks it for settings before it opens the
  display, so GTK apps show nothing for minutes; `GDK_DEBUG=no-portals`
  avoids it. libdecor's GTK plugin hangs the same way in clients such as
  `es2gears_wayland` (`LIBDECOR_PLUGIN_DIR=<empty dir>` avoids it). Neither
  is specific to virgl.
