# GL clients through virgl (experimental)

Guest OpenGL / GLES clients can render on the host GPU with Mesa's **virgl**
driver (virtio-gpu-gl in QEMU), while their windows are still composited
rootless by VgpuHost. This needs the patched QEMU in `utm-qemu` (branch
`utm-10.0.12`), which can copy a virgl resource into an IOSurface on request.

```
GL client ─ Mesa virgl ─▶ virtio-gpu resource (rendered by QEMU/virglrenderer/ANGLE)
    │ wl_buffer (dma-buf)
proxy: PRIME import on the virtio-gpu node → res_id, VIRTGPU_WAIT at commit
    │ OOB dmabuf ref, flags = VGPU_DMABUF_REF_VIRGL
VgpuHost: on commit, EXPORT res_id ─unix socket─▶ QEMU copies it into an IOSurface
          sample the IOSurface as an MTLTexture ─▶ window's CAMetalLayer
```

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

## Running

QEMU must be the patched build with `iosurface-export` set and the usual vgpu
devices (nvdimm + `org.vgpu.ctrl.0`). From `utm-qemu`:

```bash
VM=/path/to/vm.utm RUN_DIR=/tmp/vgx EXPORT_SOCK=/tmp/vgx/export.sock VGPU_DIR=/tmp/vgpu vgpu/run-vm.sh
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

## Measured (M3 Pro, Ubuntu 26.04 guest, Mesa 26.0.8)

| client | buffer | result |
|---|---|---|
| weston-simple-egl | 250×250 | correct, upright |
| es2gears_wayland | 300×300 | 120 FPS (display rate) |
| gtk4-widget-factory, GSK `gl` | 3080×1790 | correct; export ≈1.0–1.2 ms average, spikes to ≈3.5 ms |
| vkcube (guest ICD) | — | unchanged (binds dmabuf v3) |

Mesa re-creates its wl_buffers once after the first surface feedback, as
it does with other compositors, and then reuses them.

## Limitations

- Every frame is a GPU copy in QEMU (`glFinish` on QEMU's main loop) plus a
  synchronous socket round trip on VgpuHost's main thread.
- The proxy blocks in `DRM_IOCTL_VIRTGPU_WAIT` before forwarding a commit, on
  its single client thread, so a slow GL client delays the others.
- IOSurfaces are global (`IOSurfaceLookup`); any local process can read them.
- Whole-buffer copies (damage is ignored); one export client per QEMU.
- With libdecor's GTK plugin and no session bus/portal (e.g. over SSH),
  libdecor clients such as `es2gears_wayland` hang in D-Bus before drawing:
  this is unrelated to virgl (`LIBDECOR_PLUGIN_DIR=<empty dir>` avoids it).
