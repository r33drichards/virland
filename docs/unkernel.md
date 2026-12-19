# NixOS with Unkernel

Virland runs the same AArch64 guest on x86-64 Linux, ARM64 Linux and Apple
Silicon macOS. Both hosts can stream XFCE to Moonlight Web in the browser.
macOS can also show each Wayland app in a native window.

New managed guests use the [clever-wasm runtime](clever-wasm.md).
Choose `--runtime node` to use V8. Existing instances, snapshots and
checkpoints keep their runtime. Older ones without a runtime field use Node.
The standalone `scripts/start-unkernel.sh` launcher also uses Node.

## Install

Run `nix profile add .#virland` or `nix run .#virland -- list --json`.
The Linux CLI builds separately from the guest. Use `--image REF` or `--wasm-image PATH`
on create or update, or set `VIRLAND_GUEST_IMAGE` before creating an instance.
The macOS flake bundles the guest. To build the image on either system, run
`nix build .#unkernelImage` with an `aarch64-linux` builder and use
`result/computer-use.wasm`. Keep the image available for the lifetime of
the guest, including while hibernated.

The source CLI is `scripts/virland`. It uses Node.js 24.20+ with JSPI and npm.
For clever-wasm it builds the helper with Nix or uses the executable at
`VIRLAND_CLEVER_WASM`. Binary archives and Nix packages include the helper.
Linux needs util-linux and GNU coreutils (9.5+ for atomic in-place restore
with `mv --exchange`). macOS needs the Xcode command-line tools. With a
prebuilt image and no Nix, the launcher uses curl and patch to prepare the
pinned desktop operations module. For runtime development, `create NAME --minimal`
uses Unkernel's bundled BusyBox Linux with a writable `/data` disk. Add
`--runtime node` to run it from source without Nix or a helper. Its reserved MCP port forwards HTTP to
guest port 8080, where you can run your own server.

## Registry images

New Git tags that are valid container tags publish
`ghcr.io/r33drichards/virland/computer-use:TAG`. The workflow packages
`/computer-use.wasm` in a scratch image for `wasi/wasm`. The file must be
a Virland guest with its embedded EROFS root filesystem. Unkernel runs the
guest. No container daemon is required to pull or boot it.

The Nix package includes crane, Bash and tar. Install these for `--image`
when running from a checkout. For private images, authenticate with
`crane auth login ghcr.io` using a token with package read access. GHCR
packages default to private. The owner can make the package public after
the first push to enable anonymous pulls.

Pass a tag or a digest such as `ghcr.io/r33drichards/virland/computer-use@sha256:…`
to `virland create NAME --image REF` or `virland update NAME --image REF`.
Use a version matching the CLI. Inspect the instance with `virland inspect NAME`
to see the pinned `image` and local `wasmImage`. Starts and resumes use that
file offline. Keep it under the state directory's `images/` while instances
or snapshots reference it. To refresh a moving tag, stop the guest and run
update with the tag again. A failed pull leaves the previous settings intact.

Run `node --test scripts/test-registry.mjs` to exercise pulls against a
temporary local registry with crane.

## Moonlight Web desktop

Release archives and the Nix package contain Sunshine, Moonlight Web,
their ARM64 Linux libraries and the browser client. Supply a full
Computer Use guest as usual. The streaming tools work with the existing
v0.3.0 guest. No container runtime or host display server is needed.

```sh
virland create desk --wasm-image /path/to/computer-use.wasm --headless --web-port 18082 --idle-timeout 10m
virland start desk --on-demand
virland list
```

Open [the desktop](http://127.0.0.1:18082/desktop) in a browser with
H.264 WebCodecs support, such as current Chrome or Edge. Opening the page
wakes the guest and pairs Moonlight Web with Sunshine automatically.
Allow time for the first boot and software encoder initialization.
Use the Moonlight sidebar for fullscreen, keyboard controls and statistics.
Only one viewer can connect per instance. Close its tab before connecting
from another device. Refresh the page to start a new session after disconnect.

For a remote host, use a private tunnel such as
`ssh -N -L 127.0.0.1:18082:127.0.0.1:18082 user@host` and open the same
loopback URL locally. Keep the listener private. Anyone with access to
it can control the guest without a login. The supervisor checks Host
and WebSocket Origin and exposes only the client assets, two read-only
bootstrap endpoints and the stream. The services bind to the guest's
loopback interface. While streaming is enabled, Virland reserves guest
TCP ports 18883, 47984, 47989, 47990 and 48010 against generic forwarding.
Native Moonlight apps cannot reach this private Sunshine endpoint.

The browser shows one XFCE desktop at 1280×800. It requests 15 fps at
5 Mbps using software H.264. Actual frame rate depends on host CPU and
guest load. Keyboard, mouse and scrolling use the guest seat.
There is no guest audio, gamepad forwarding, host clipboard sync or
individual window pop-out. The detached Wayland display stays private.
The full desktop uses the X11 version of `desktop_execute`.

### Migrating an existing instance

On a stopped instance use `virland update desk --desktop --web-port 18082`.
A nonzero web port implies `--desktop` and conflicts with explicit
`--rootless` or `--minimal`. Old rootless browser instances switch to
XFCE on cold boot. Resume and stop any old rootless hibernation first.
Web streaming is disabled for that resume. Use
`virland update desk --web-port 0 --rootless` to return to a rootless
guest without browser access. A snapshot fork starts with the web port
disabled unless a new one is specified.

If the page returns 503, check `guest.log` under the directory reported by
`virland inspect desk`. Check that the full guest has started XFCE and the
guest ports listed above are free. A viewer keeps the guest awake. Closing
it stops the streaming processes and discards the temporary pairing. An
unconnected page times out after 90 seconds of inactivity.

### Building the streaming bundle

From a checkout the first web-enabled start runs
`python3 guest/unkernel/moonlight/build.py` automatically. Python 3.9+
with lzma support and curl are build dependencies. To prepare for offline
use, run the same command ahead of time. It verifies SHA-256 hashes and
caches the bundle under `build/moonlight`. Release builds copy it into
`lib/virland/node_modules/.virland-moonlight`. Nix builds supply the
same pinned inputs through the Nix store. See the
[streaming source and license notes](../guest/unkernel/moonlight/SOURCES.md).

## Hibernate and wake on demand

On Linux, add `--image REF` or `--wasm-image PATH` to the create command
unless you have set `VIRLAND_GUEST_IMAGE`. Use a current image built with the
pinned Unkernel version, which includes the systemd task parking fix.

```sh
virland create work --headless --idle-timeout 10m --forward 18100:3000
virland start work --on-demand
virland inspect work
```

Use the MCP URL from `inspect` or connect to the extra TCP forward. The
listener binds only to `127.0.0.1`. The first request waits for startup.
Concurrent requests share one boot or restore. Allow time for a cold boot
in the client. Virland retries connections to a starting service before
sending data and never retries a submitted tool call.

| Command | Effect |
| --- | --- |
| `virland start work --on-demand` | Start listeners only. An already running guest stays running. |
| `virland start work` | Boot now or resume a saved machine. |
| `virland hibernate work` | Save memory and release the VM process. Keep listening. |
| `virland stop work` | Close listeners. Shut down a running VM or retain a sleeping VM's checkpoint. |
| `virland exec work -t` | Wake a listening instance and open a shell. |
| `virland list`, `inspect`, `windows` | Inspect without waking the guest. |

`waiting` means the first request will boot a fresh guest. `sleeping` means
the listener is armed with a saved machine. `hibernated` means the saved
machine has no listener. After a host restart, run `start NAME --on-demand`
to rearm the listener. The host itself must be awake.

Auto-hibernation is off by default. For an existing stopped instance, run
`virland update work --idle-timeout 10m`. Use integer seconds, minutes or
hours (`30s`, `10m`, `1h`), or `0` to disable. The timer starts after the last
command, HTTP response or forwarded TCP connection ends. Idle HTTP keep-alive
sockets do not count. An open streaming response (including an SSE subscription),
an interactive shell, a browser viewer, or a long-lived TCP connection keeps
the VM awake. A background tab can keep a stream connected.
Close all viewer tabs before running `virland hibernate`.
Attached macOS windows defer automatic sleep. Use `--headless` for unattended
instances. Background tasks inside the guest can be frozen even when they
are computing. Disable the timer for jobs that must continue without clients.

The supervisor retains the disk lock and listeners while the VM is asleep.
Unkernel parks the tasks, makes the disk durable, then commits the encoded
machine under `instances/NAME/hibernate/`. A failed save lets the guest
continue. The checkpoint is private but unencrypted and can contain secrets.
Allow free disk space for guest memory. Keep the original Wasm image, data
disk and any `.img.kwsnap` generation sidecar together and unchanged. Resume
with the same runtime that created the checkpoint. A resume
checks the memory checksum, root filesystem, kernel, devices, CPU count and
writable disk. A rejected checkpoint is retained for diagnosis in `guest.log`.

Guest processes and memory survive. Unkernel resets TCP and vsock connections,
so network clients may need to reconnect or reinitialize their sessions.
Managed guests keep their Wayland compositor in the VM. The host reconnects
to the same windows on both the primary and detached displays, including
open terminals and Chromium tabs.

If an older image uses a host-side compositor, Virland defers idle sleep and
rejects manual hibernation while that display is connected. Save your work
and stop the instance. Update the bundled Mac package or run
`scripts/build-unkernel-image.sh` from a checkout. If you selected an image
explicitly, point the instance at the rebuilt image with
`virland update work --wasm-image /path/to/computer-use.wasm` before starting again.

A successful resume consumes the checkpoint. For a reusable disk backup,
resume with `start`, then run `stop` and `snapshot`. The same clean stop is
needed before updating settings or replacing a guest disk.

## Launch an unmanaged guest

For a foreground Linux guest or the macOS desktop launcher, run the script
below. Use the managed CLI above for hibernation and on-demand wake.

```sh
scripts/start-unkernel.sh
```

On macOS, run `htop` in the **NixOS Terminal** window. To open Chromium in another
window and verify the MCP connection from the Mac, run this smoke check with
Python 3.10 or newer once the terminal is open.

```sh
python3 guest/unkernel/computer-use/smoke.py --url http://127.0.0.1:18081/mcp
```

The test leaves the **Computer Use Browser Smoke** tab open. In the guest's
**NixOS Terminal**, run `chromium` or `chromium https://example.com` to open
a Chromium window. Use the Mac's **Window** menu to switch between apps.
Close individual apps with their window controls, or quit **Virland
Unkernel** with Command-Q to shut the guest down.

Use Command-C and Command-V to copy and paste text between a guest window and
the Mac. In a terminal inside XFCE, use Command-Shift-C and Command-Shift-V.
Hold Shift while dragging text in foot when a terminal program is using the
mouse.

The MCP-JS gateway uses Streamable HTTP at `http://127.0.0.1:8080/mcp`
inside the guest and `http://127.0.0.1:18081/mcp` on the Mac by default.
Override the Mac port if 18081 is already in use. Add `--forward` once per
additional guest service you want to reach.

```sh
scripts/start-unkernel.sh --mcp-port 18083 --forward 18084:3000
```

That example forwards Mac port 18083 to the guest MCP on 8080 and Mac port
18084 to guest port 3000. The guest service listens on guest loopback.
Every host listener binds to `127.0.0.1`.

## Manage instances from the host

Create an instance, boot it, and run a command inside it.

```sh
virland create work
virland start work
virland list
virland inspect work
virland exec work -- htop --version
virland exec work -t
```

`create` assigns an available MCP port and saves the settings. Each instance
gets its own writable disk on first boot. On macOS, a guest shows native windows by
default. Pass `--headless` to `create` to start with its windows detached.
Use `list --json` or `inspect` to look up endpoints and state paths
programmatically.

Guest Codex uses the gateway automatically under the name `computer-use`.
If a persistent home has an older entry on port 8081, update it from the
guest shell and start a new Codex session.

```sh
codex mcp add computer-use --url http://127.0.0.1:8080/mcp
```

From the Mac, use the MCP URL shown by `virland list`. Call the guest
tools through `run_js`. Use `mcp.listTools()` to discover them and
`mcp.callTool("browser", "browser_execute", args)` or
`mcp.callTool("exec", "exec", args)` to run them.

`exec` runs as the guest's `computer-use` account and returns the command's
exit status. It streams piped input and keeps stdout and stderr separate.
`-t` starts an interactive terminal. Pass `--user root` to run as guest
root and `--cwd` to set the working directory.

```sh
virland exec work -t -- codex
virland open work foot
virland open work chromium --new-window about:blank
virland open work --headless -- foot --title 'Background terminal'
virland windows work
virland attach work c1s3
virland detach work c1s3
```

`open` launches programs in the guest's graphical session. They can keep
running after the command returns. `open --headless` starts Wayland apps on a
guest display whose windows start detached. An app that reuses an existing
process can open on that process's display.

`windows` shows the IDs and attachment state of guest windows. Use
`windows --json` for structured output. `attach` shows a window on the Mac,
and `detach` hides it while the guest app keeps running. `connect` also
attaches a window. When you start a `--headless` guest from a macOS graphical
login, you can attach its windows later. You can detach and attach the whole
XFCE desktop using its window ID.

The NixOS profile applies the vendored Zsh, Oh My Zsh, and Atuin settings
from `~/darwin`. It creates a writable `~/.zshrc` for local additions the
first time the guest starts.

Guests have the Nix CLI and flakes enabled. To add a package to your guest's
user profile, run this in the guest terminal.

```sh
nix profile add nixpkgs#tmux
```

```sh
virland stop work
virland update work --cpus 2 --memory-mib 2048 --forward 18100:3000
virland start work
```

Update settings while the instance is stopped. A new list of `--forward`
arguments replaces its previous forwards. Pass `--clear-forwards` to remove
them. Use `--mcp-port` to choose a specific MCP port.

`virland delete work` shuts down the instance and moves its directory to
`deleted/` inside the state directory. To recover it when the name is free,
move the printed archive path back to `instances/work/` in that directory.

The installed CLI keeps its state at `~/.local/state/virland`, or under
`$XDG_STATE_HOME/virland` when set. The source CLI at `scripts/virland`
defaults to `.state/unkernel` in the checkout. Set `VIRLAND_STATE_DIR` to
use a specific state directory with either CLI. Each managed instance in
`instances/NAME/` has a private Unix socket for lifecycle requests and
uses Unkernel's vsock terminal service for guest commands.

### Disk snapshots

```sh
virland stop work
virland snapshot work before-update
virland snapshots work
virland restore work before-update
virland start work
```

Snapshots under `snapshots/NAME/LABEL/` preserve the writable disk and instance
settings. A version 2 `snapshot.json` records the Wasm image in
`config.wasmImage`. Virland records the image used at boot and pins its Nix
store path when saving a snapshot. The writable disk uses an APFS clone or Linux reflink when
available. Restore requires a version 2 manifest and its Wasm image.

Stop the instance before taking a snapshot or restoring in place. Restore
archives the previous state under `deleted/` and leaves the restored instance
stopped. `virland start` boots a fresh guest from the saved disk and Wasm image.
Snapshots are listed by original instance name even after that instance is
deleted. Use `snapshots NAME --json` for structured output.

```sh
virland restore work before-update --as work-copy --forward 18101:3000
virland start work-copy
```

Restoring under a new name works while the original instance is running. By
default the copy gets a free MCP port. Use `--forward` to set its extra
forwards. Restore accepts the same options as `create` and `update`.

### Back up and recover a snapshot

An off-machine backup needs `snapshot.json`, `nixos-computer-use-data.img`, and
the `.wasm` file referenced by `config.wasmImage`. Save the Wasm file alongside
the snapshot, since the manifest's absolute path belongs to the original Mac.
With `jq` installed, package the `work/before-update` snapshot with its image.

```sh
state="${VIRLAND_STATE_DIR:-${XDG_STATE_HOME:-$HOME/.local/state}/virland}"
snapshot="$state/snapshots/work/before-update"
image=$(jq -er '.config.wasmImage' "$snapshot/snapshot.json")
tar -cf work-before-update.tar \
  -C "$snapshot" snapshot.json nixos-computer-use-data.img \
  -C "$(dirname "$image")" "$(basename "$image")"
```

On the recovery Mac, extract into a new snapshot directory, move the image
into Virland's `images/` directory, and update the manifest to use its local
path. Then restore to a new instance and boot it.

```sh
state="${VIRLAND_STATE_DIR:-${XDG_STATE_HOME:-$HOME/.local/state}/virland}"
mkdir -p "$state"
state=$(cd "$state" && pwd -P)
snapshot="$state/snapshots/work/before-update"
mkdir -p "$(dirname "$snapshot")" "$state/images"
mkdir "$snapshot"
tar -xf work-before-update.tar -C "$snapshot"
image_name=$(jq -er '.config.wasmImage | split("/") | last' "$snapshot/snapshot.json")
image_dir=$(mktemp -d "$state/images/recovered.XXXXXX")
image="$image_dir/$image_name"
mv "$snapshot/$image_name" "$image"
jq --arg image "$image" '.config.wasmImage = $image' \
  "$snapshot/snapshot.json" > "$snapshot/snapshot.json.new"
mv "$snapshot/snapshot.json.new" "$snapshot/snapshot.json"

virland restore work before-update --as work-recovered
virland start work-recovered
```

### Desktop automation

In rootless mode, `desktop_execute` views and controls a guest Wayland
window. Call `getWindows` through `run_js` for the same window IDs used by
the CLI, then pass `windowId` to select one. Omitting it selects the focused
guest window. Screenshots and input share window-relative coordinates.
Detached windows remain available to the tool, and the automation pointer
appears in screenshots and attached Mac windows.

```js
await mcp.callTool("browser", "desktop_execute", {
  windowId: "hc1s3",
  operations: [{ type: "screen.grab" }],
});
```

### Full desktop

Use `--desktop` for a single XFCE desktop window and the X11
`desktop_execute` tool (screen, mouse and keyboard). Set the mode when
creating an instance or update it while the instance is stopped.

```sh
virland create desktop --desktop
virland start desktop
virland list
```

In full desktop mode, call `mcp.callTool("browser", "desktop_execute", args)`
through the same gateway. Combine `--desktop` and `--headless` to keep
desktop automation available while XFCE starts detached.

## How it works

```text
Managed NixOS guest (Unkernel)                  Host
XFCE -> Xwayland -> Sunshine <-> Moonlight Web
          ^ XTest                      |         Virland browser endpoint
          |                            +--vsock--> HTTP + WebSocket
          +-- Sunshine input
Wayland apps -> wlandr ------------------vsock--> wland viewer -> macOS windows
systemd -> Computer Use MCP :8080 <--- vsock <--- 127.0.0.1:18081
```

**Boot.** `computer-use.wasm` contains the kernel and boot assets from the
pinned Unkernel SDK and a Zstandard-compressed EROFS filesystem in a custom
section. With the Node runtime, Virland passes the executable bytes to the Unkernel worker and
exposes the filesystem as a read-only block disk through a private loopback
range reader. The clever-wasm helper reads the same disk directly at its
offset in the image. The initramfs mounts the `kwroot` volume, and the boot script
sets up networking and enters NixOS stage 2. The default guest has four CPUs
and 3 GiB of memory. Its DNS forwarder is `10.0.2.3`.

**Windows.** A guest systemd service starts the wland relay, the graphical
session, and the MCP-JS gateway. In rootless mode, foot and Chromium connect
as Wayland clients. AppKit provides the native window controls. Managed instances run
`wlandr --profile session`.
The relay owns the client connections and sends window state and pixels to
the Node viewer over vsock. After a restore it replays the scene to the new
viewer. The Swift host creates one Virland `CompositorWindow` per toplevel,
using the same native window and key map as the existing host. It receives
RGBA frames over a pipe and sends window focus, resize, close, pointer, and
evdev key events back with the toplevel ID. Wland handles placement and input
delivery in the guest. In desktop mode the exported toplevel is the rootful
Xwayland output, with XFCE and Chromium sharing its X11 display.

**MCP.** The gateway on guest port 8080 starts the browser and exec workers
with private stdio pipes. The workers inherit the graphical session's browser
profile, display, and home directory. Browser commands drive the same
Chromium through its loopback DevTools connection. For managed instances, the supervisor proxies HTTP and TCP
over private Unix sockets to the guest process, which connects via vsock. The rootless desktop worker
uses a private vsock connection for frame capture and input on the guest's
Wayland compositor.

**State.** Each instance has a writable `nixos-computer-use-data.img` in
its state directory. It holds the guest overlay, including Chromium's profile
and MCP session state under `/var/lib/computer-use`. The systemd services see
that directory at `/data`. The host locks the disk while the guest is running.
Installing an updated flake reuses the disk when you next start the instance.

**Rendering.** The Node runtime mounts the streaming bundle read-only at
`/run/virland-moonlight`. The clever-wasm runtime uses tar to copy the
same programs and libraries into the guest over its private command
channel for each session. Both services run as `computer-use` with a
temporary home. Sunshine captures Xwayland
display `:99` directly, encodes H.264 and sends input via XTest.
Moonlight Web carries video and controls over its WebSocket transport.
The host serves the browser assets from the installed bundle and proxies
only the required data endpoints through a private socket. The Mac path
composites full RGBA windows for AppKit independently.

## Rebuild and reuse the guest

The flake fetches the pinned Computer Use source and Linux kernel bundle,
then packs the NixOS closure into the Wasm image. Build it from a checkout.

```sh
nix build .#unkernelImage
```

The source launcher uses `scripts/build-unkernel-image.sh` to link the
image into `build/unkernel`. It logs guest startup and port forwarding
to `build/unkernel/guest.log`. Managed instances log to `guest.log` in
their own directories.

Run the full-image smoke test with `jq` and curl installed. It checks
disk backup and restore, hibernation and MCP wake with the same boot ID,
and live terminal windows on both Wayland displays.
On Linux, pass the path to the Wasm image as the second argument or set
`VIRLAND_GUEST_IMAGE`. For the smaller test without NixOS, run
`node --test scripts/test-hibernate.mjs` from the checkout.

```sh
virland_build=$(nix build .#virland --no-link --print-out-paths)
scripts/test-unkernel.sh "$virland_build/bin/virland"
```

To test browser port configuration, viewer connections and access controls
without a full guest image, run the following in the checkout.

```sh
npm ci --prefix guest/unkernel --ignore-scripts
node --test scripts/test-web-*.mjs
```

With FFmpeg on PATH, run the integration test against a local guest
image. It verifies H.264 decoding, keyboard and pointer delivery inside
XFCE, cleanup and reconnection after hibernation. This uses the default
clever-wasm runtime. Set `VIRLAND_TEST_RUNTIME=node` to test V8.

```sh
VIRLAND_TEST_MOONLIGHT=/path/to/computer-use.wasm node --test scripts/test-web-moonlight.mjs
```
