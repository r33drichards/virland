# Patched QEMU for the virgl GL path

Guest GL clients (Mesa virgl) render into virtio-gpu resources inside QEMU.
To show them in rootless windows, VgpuHost asks QEMU to copy a resource into
an IOSurface and gets its id back. That request socket is the only change to
UTM's QEMU; it lives here as a patch, applied on top of UTM's own QEMU patch
and built against the libraries of the installed UTM.app. The whole chain
(guest proxy → VgpuHost → this export) is described in
[`docs/virgl_gl_path.md`](../docs/virgl_gl_path.md).

```
guest client (Mesa virgl)  ──dma-buf──▶  guest proxy: PRIME import → res_id
                                                     │ (forwarded with the commit)
VgpuHost ──unix socket: EXPORT res_id──▶ QEMU virtio-gpu-gl
         ◀── IOSurface id ──────────────  ANGLE draws the resource's texture into an IOSurface pbuffer
```

## Layout

| Path | What |
|---|---|
| `patches/0001-virtio-gpu-gl-export-virgl-resources-as-IOSurfaces.patch` | the QEMU change (applies with `patch -p1` after UTM's patch) |
| `build.sh` | fetch UTM's QEMU, apply UTM's patch and ours, build against UTM.app |
| `run-vm.sh` | boot a UTM VM bundle on this build (slirp, SSH on 127.0.0.1:2222) |
| `hvf.entitlements` | the only entitlement QEMU is signed with |
| `tests/vgx-guest.c` | guest test: renders a pattern into a GBM/EGL surface, prints res ids |
| `tests/vgx-client.c` | host test: plays the compositor, exports and checks the IOSurface |
| `tests/test-export.sh` | runs both halves end to end over SSH |

Inside the patch:

| File | What |
|---|---|
| `include/hw/display/vgpu-iosurface-export.h` | wire protocol (plain C, shared with clients) |
| `hw/display/virtio-gpu-iosurface-export.c` | the export: socket, IOSurface per resource, GL copy, reply queue |
| `hw/display/virtio-gpu-iosurface-export-mtl.m` | `MTLSharedEvent` + listener for copy completion |
| `hw/display/virtio-gpu-gl.c` | `iosurface-export=<socket path>` property |
| `meson.build`, `hw/display/meson.build` | `CONFIG_VGPU_IOSURFACE_EXPORT` (needs virgl, OpenGL, IOSurface, Metal) |

## Build

```bash
qemu/build.sh
```

Needs Xcode's command line tools and Homebrew `glib pixman libslirp pkgconf
ninja uv python@3.13`. Everything goes to `qemu/build/` (`qemu/build.sh clean`
removes it); the result is `qemu/build/out/qemu-system-aarch64`.

What it does:

1. Reads the installed UTM version (`/Applications/UTM.app`, or `UTM_APP`) and
   fetches that tag's `patches/sources` and `patches/qemu-<version>-utm.patch`
   from github.com/utmapp/UTM. The build must match the installed app,
   because it links the app's libraries. Tested with UTM **v5.0.8**; another
   version builds with a warning if the patch still applies (`UTM_TAG`
   overrides the tag).
2. Downloads UTM's QEMU tarball (`QEMU_SRC`), applies UTM's patch, then
   `patches/*.patch`. Downloads are cached in `qemu/build/downloads` and
   checked against pinned sha256s. The source tree is re-extracted whenever
   a patch changes.
3. UTM.app ships dylibs but no headers. It collects them, pinned to what that
   UTM release builds from: virglrenderer and libepoxy at UTM's commits
   (epoxy's generated headers, with its ANGLE extensions, via meson), the
   spice-server/-protocol release tarballs, Khronos and ANGLE GLES2 headers
   at fixed commits; glib, pixman and slirp headers come from Homebrew
   (QEMU pins the glib API it uses). pkg-config files point at UTM.app's
   frameworks, through a `pkg-config` wrapper that sees nothing else.
4. Configures a minimal QEMU (aarch64-softmmu, HVF, SPICE with GL,
   virglrenderer, slirp; no UI, tools, docs or audio), builds only
   `qemu-system-aarch64`, refuses the binary if it links anything outside
   UTM.app and the system (two glib copies in one process are not
   survivable), signs it ad hoc with `hvf.entitlements`, and builds
   `vgx-client`.

`--disable-pvg`: the ParavirtualizedGraphics task APIs are gone from the
macOS 27 SDK; the GL path does not use PVG.

## Run

```bash
VM="/path/to/Ubuntu.utm" RUN_DIR=/tmp/vgx EXPORT_SOCK=/tmp/vgx/export.sock VGPU_DIR=/tmp/vgpu qemu/run-vm.sh
```

`VGPU_DIR` attaches vgpu-wayland's devices (nvdimm shared memory and the
`org.vgpu.ctrl.0` port, as in [`docs/utm_setup.md`](../docs/utm_setup.md));
VgpuHost then connects with `--connect-unix $VGPU_DIR/vgpu_ctrl.sock --shm
$VGPU_DIR/vgpu_shm.bin --virgl-export $EXPORT_SOCK`.

QEMU runs with UTM.app's frameworks (`DYLD_FRAMEWORK_PATH`) and ANGLE on
Metal, as UTM does (`ANGLE_DEFAULT_PLATFORM=metal`; unset, ANGLE uses its
OpenGL backend and the copy falls back to a blocking `glFinish`). It is signed
with only `com.apple.security.hypervisor`, so networking is slirp, not vmnet.
The VM must not be running in UTM at the same time (same disk image).

## Test

End to end, without VgpuHost (needs SSH to the guest with passwordless sudo):

```bash
SSH="ssh -p 2222 user@127.0.0.1" EXPORT_SOCK=/tmp/vgx/export.sock qemu/tests/test-export.sh [png_dir]
```

or by hand (the guest needs read access to `/dev/dri/renderD128`):

```bash
# guest
gcc -O2 -Wall vgx-guest.c -o vgx-guest -lEGL -lGLESv2 -l:libgbm.so.1
sudo ./vgx-guest            # prints: RES <res_id> 1280 800 0   (-s: GBM_BO_USE_SCANOUT)
# host
qemu/build/out/vgx-client /tmp/vgx/export.sock <res_id> -n 200 -o out.png
```

The `scanout` case fails with ANGLE on Metal (see below); the others must pass.
With VgpuHost, use `guest/tests/virgl_fresh` (see `docs/virgl_gl_path.md`).

## How the copy works

- Runs on QEMU's main loop (where virgl runs). `virgl_renderer_force_ctx_0()`
  makes vrend's context current so the export's own GL context joins vrend's
  share group, and is called again afterwards to hand GL back to vrend.
- Per resource: `IOSurfaceCreate` (BGRA) → `eglCreatePbufferFromClientBuffer
  (EGL_IOSURFACE_ANGLE)` → `eglBindTexImage` onto a texture/FBO, the same
  sequence UTM's SPICE display uses. Kept and reused while the client is
  connected; recreated if the resource size changes.
- Per export:
  1. Drain the virtio-gpu control queue, so vrend has been handed everything
     the guest submitted before it asked; the guest does not wait on its
     buffer's fence.
  2. Draw the resource's `tex_id` into that FBO, flipping unless the resource
     is `Y_0_TOP`.
  3. Fence the copy with an `MTLSharedEvent` (`EGL_ANGLE_metal_shared_event_
     sync`), `glFlush`, and reply from the event's listener (handed to the
     main loop with a bottom half) once the copy is complete. The main loop
     spends ~0.1 ms per export instead of waiting ~1 ms in `glFinish`.
  4. Replies go out in request order, so a client can pipeline requests.

Environment knobs: `VGX_STATS=1` prints timing every 300 exports;
`VGX_NO_MTL_EVENT=1` forces the `glFinish` path; `VGX_NO_DRAIN=1` and
`VGX_NO_WAIT=1` remove the ordering/completion guarantees (negative tests).

## Updating the patch

Keep a git tree of UTM's QEMU (tarball + UTM's patch as the base commit), make
changes there, and regenerate:

```bash
git diff <base> HEAD > qemu/patches/0001-....patch   # keep the description header
```

When UTM moves to a new release, install it, run `qemu/build.sh` (it fetches
the new tag), fix the patch if it no longer applies, and add the tag's patch
sha256 to the tested list in `build.sh`.

## Limitations

- With ANGLE on Metal, resources allocated with `VIRGL_BIND_SCANOUT` (native
  `MTLTexture`s in UTM's virglrenderer) export as black. Wayland clients don't
  allocate scanout buffers unless the compositor's dma-buf feedback asks for
  them, and VgpuHost's does not.
- IOSurfaces are global (`kIOSurfaceIsGlobal` + `IOSurfaceLookup`, deprecated):
  any local process can look them up. Passing `IOSurfaceCreateMachPort` over
  XPC would fix that.
- Always a whole-buffer GPU copy; one export client per QEMU.
- At device teardown, a Metal listener that has not fired yet keeps a small
  context alive on purpose (never freed).
