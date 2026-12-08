# NixOS with Unkernel

Virland can open NixOS Wayland apps in separate macOS windows. The guest
includes a foot terminal, Chromium, `htop`, Codex, and a Computer Use MCP server.

## Install

Use an Apple Silicon Mac with Nix. Configure an `aarch64-linux` builder to
build any guest packages missing from the Nix cache. The flake packages the
CLI, native Mac app, Node dependencies, and Wasm guest image. The build embeds
the NixOS closure in `computer-use.wasm`.

```sh
nix profile add .#virland
virland list
```

Use `nix run .#virland -- list --json` to run the CLI directly from the flake.

## Run headless on Linux

On x86_64 or AArch64 Linux, install the CLI and supply an existing
`computer-use.wasm` from a Virland build or from a portable snapshot.

```sh
nix profile add .#virland
virland create work --wasm-image /path/to/computer-use.wasm
virland start work
virland exec work -- uname -m
virland inspect work
```

Linux instances start headless and expose the MCP endpoint shown by
`virland inspect`. The guest reports `aarch64` because Unkernel runs AArch64
guest programs on both Linux host architectures. Use `virland stop work` to
shut it down. The native window commands run on Apple Silicon Macs.

Extract a backup into your Linux Virland state directory and follow the
[recovery instructions below](#back-up-and-recover-a-snapshot). Portable
snapshots supply their own image. For a v1 backup, pass an existing Wasm
image to `virland restore` with `--wasm-image`.

## Launch from a checkout

The source launcher uses the Xcode command-line tools and Node.js 24 or newer.

```sh
scripts/start-unkernel.sh
```

Run `htop` in the **NixOS Terminal** window. To open Chromium in another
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

## Manage instances from the Mac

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
gets its own writable disk on first boot. A guest shows native windows by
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
`virland list --archives` reports each archive's last metadata change and
allocated bytes for its disk and any bundled Wasm image. The reported
allocation can include blocks shared by APFS clones. Add `--json` for paths
and byte counts in JSON.

The installed CLI and the Linux source launcher keep state at
`~/.local/state/virland`, or under `$XDG_STATE_HOME/virland` when set.
The macOS source launcher at `scripts/virland` defaults to `.state/unkernel`
in the checkout. Set `VIRLAND_STATE_DIR` to use a specific state directory.
Each managed instance in `instances/NAME/` has a private Unix socket for
lifecycle requests and uses Unkernel's vsock terminal service for guest
commands.

### Disk snapshots

```sh
virland stop work
virland snapshot work before-update
virland snapshots work
virland restore work before-update
virland start work
```

Each snapshot under `snapshots/NAME/LABEL/` contains `snapshot.json`,
`nixos-computer-use-data.img`, and `computer-use.wasm`. The version 2 manifest
references the bundled image by filename and records the data disk's size,
SHA-256, and format version. Virland uses APFS clones on macOS and reflinks
on Linux when the filesystem supports them. Linux copies preserve sparse
regions of the writable disk. Budget space for the allocated blocks when
cloning across filesystems or using a filesystem without reflinks.

Stop the instance before taking a snapshot or restoring in place. Restore
verifies the disk before archiving any previous state under `deleted/`.
In-place restore on Linux requires atomic directory exchange on the state
filesystem. Restore copies the disk and Wasm image into the restored
instance directory.
`virland start` then boots the stopped instance using those files.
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

Archive the contents of the snapshot directory.

```sh
state="${VIRLAND_STATE_DIR:-${XDG_STATE_HOME:-$HOME/.local/state}/virland}"
snapshot="$state/snapshots/work/before-update"
tar -cf work-before-update.tar -C "$snapshot" \
  snapshot.json nixos-computer-use-data.img computer-use.wasm
```

On the recovery host, extract into a new snapshot directory and restore from
it. Set `VIRLAND_STATE_DIR` to the directory you use for the extraction.

```sh
export VIRLAND_STATE_DIR="${VIRLAND_STATE_DIR:-${XDG_STATE_HOME:-$HOME/.local/state}/virland}"
snapshot="$VIRLAND_STATE_DIR/snapshots/work/before-update"
mkdir -p "$(dirname "$snapshot")" &&
mkdir "$snapshot" &&
tar -xf work-before-update.tar -C "$snapshot" &&
virland restore work before-update --as work-recovered &&
virland start work-recovered
```

Use `scripts/virland` from a checkout if the recovery Mac has yet to build
the guest image. The source launcher builds the host tools and boots from
the Wasm image copied into the restored instance.

### Recover a legacy backup

Put the version 1 manifest and data disk under `snapshots/NAME/LABEL/` in
the state directory. Supply an existing `computer-use.wasm` image when
restoring. The command recovers the data disk into a new Wasm instance.

```sh
virland restore work before-update --as work-recovered \
  --wasm-image /path/to/computer-use.wasm
virland start work-recovered
```

Early version 2 backups that reference an absolute image path also accept
`--wasm-image`. A legacy restore pins a supplied Nix store image locally.
For older manifests without a saved checksum, Virland checks the ext4
superblock and volume size. Take a new snapshot of the recovered instance
to get a bundled image and recorded SHA-256.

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
NixOS guest (Unkernel)                          macOS
foot / Chromium -> Wayland -> wlandr --vsock--> wland in Node
                       wl_shm -> kwshm -------> shared-buffer views
                                                -> per-toplevel RGBA
                                                -> Virland NSWindow
                 Wayland input <----- wland <----- AppKit events

systemd -> Computer Use MCP :8080 <--- vsock <--- 127.0.0.1:18081
```

**Boot.** `computer-use.wasm` contains the kernel and boot assets from the
pinned Unkernel SDK and a Zstandard-compressed EROFS filesystem in a custom
section. Virland passes the executable bytes to the Unkernel worker and
exposes the filesystem as a read-only block disk through a private loopback
range reader. The initramfs mounts the `kwroot` volume, and the boot script
sets up networking and enters NixOS stage 2. The default guest has four CPUs
and 3 GiB of memory. Its DNS forwarder is `10.0.2.3`.

**Windows.** A guest systemd service starts the wland relay, the graphical
session, and the MCP-JS gateway. In rootless mode, foot and Chromium connect
as Wayland clients. Chromium uses the compositor's frame, so its window
controls come from AppKit. The relay sends Wayland over vsock and refers to
guest shared-memory buffers by handle. On the Mac, Node maps those buffers
through Unkernel's shared-memory API and uses wland to composite each Wayland
toplevel. The Swift host creates one Virland `CompositorWindow` per toplevel,
using the same native window and key map as the existing host. It receives
RGBA frames over a pipe and sends window focus, resize, close, pointer, and
evdev key events back with the toplevel ID. Wland handles placement and input
delivery in the guest. In desktop mode the exported toplevel is the rootful
Xwayland output, with XFCE and Chromium sharing its X11 display.

**MCP.** The gateway on guest port 8080 starts the browser and exec workers
with private stdio pipes. The workers inherit the graphical session's browser
profile, display, and home directory. Browser commands drive the same
Chromium through its loopback DevTools connection. The Node launcher connects
each host TCP listener to its guest port over vsock. The rootless desktop worker
uses a private vsock connection for frame capture and input on the guest's
Wayland compositor.

**State.** Each instance has a writable `nixos-computer-use-data.img` in
its state directory. It holds the guest overlay, including Chromium's profile
and MCP session state under `/var/lib/computer-use`. The systemd services see
that directory at `/data`. The host locks the disk while the guest is running.
The `data-disk.json` sidecar records the layout version paired with the image's
`virland.rootfs.v1` section. Virland checks the version on start and restore.
An image with a new persistent layout must use a new section and disk version.

**Rendering.** Unkernel can expose software Wayland buffers as shared views
to the Node compositor. The RGBA composition and the pipe to the macOS host
copy pixels.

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

Run the snapshot smoke test on Linux or an Apple Silicon Mac with `jq` and
`curl` installed. It verifies portable restore, version 1 recovery, disk
integrity checks, archive reporting, and the forwarded MCP endpoint.

```sh
virland_build=$(nix build .#virland --no-link --print-out-paths)
scripts/test-unkernel.sh "$virland_build/bin/virland"
```

On Linux, pass an existing image as the second argument.

```sh
scripts/test-unkernel.sh "$virland_build/bin/virland" /path/to/computer-use.wasm
```
