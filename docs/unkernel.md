# NixOS with Unkernel on macOS

Virland can open NixOS Wayland apps in separate macOS windows. The guest
includes a foot terminal, Chromium, `htop`, and a Computer Use MCP server.

## Try it

Use an Apple Silicon Mac with the Xcode command-line tools, Node.js 24 or
newer, and Nix configured with an `aarch64-linux` builder. The first build
downloads the Linux packages and writes a multi-gigabyte ext4 image. The
launcher uses the existing image on later runs.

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

The MCP URL is `http://127.0.0.1:18081/mcp`. The server uses Streamable HTTP.
Override the local MCP port if you already have a session on 18081. Add
`--forward` once per additional guest service you want to reach.

```sh
scripts/start-unkernel.sh --mcp-port 18083 --forward 18084:3000
```

That example forwards Mac port 18083 to the guest MCP on 8080 and Mac port
18084 to guest port 3000. The guest service listens on guest loopback.
Every host listener binds to `127.0.0.1`.

## Manage instances from the Mac

`scripts/virland` manages named guests. Create an instance, boot it, and
run a command inside it.

```sh
scripts/virland create work
scripts/virland start work
scripts/virland list
scripts/virland inspect work
scripts/virland exec work -- htop --version
scripts/virland exec work -t
```

`create` assigns an available MCP port and saves the settings. Each instance
gets its own writable disk on first boot. A guest shows native windows by
default. Pass `--headless` to `create` to run its services without displaying
those windows. Use `list --json` or `inspect` to look up endpoints and state
paths programmatically.

`exec` runs as the guest's `computer-use` account and returns the command's
exit status. It streams piped input and keeps stdout and stderr separate.
`-t` starts an interactive terminal. Pass `--user root` to run as guest
root and `--cwd` to set the working directory.

```sh
scripts/virland stop work
scripts/virland update work --cpus 2 --memory-mib 2048 --forward 18100:3000
scripts/virland start work
```

Update settings while the instance is stopped. A new list of `--forward`
arguments replaces its previous forwards. Pass `--clear-forwards` to remove
them. Use `--mcp-port` to choose a specific MCP port.

`scripts/virland delete work` shuts down the instance and moves its directory
to `.state/unkernel/deleted/`. The command prints the archive path. To recover
it when the name is free, move the archived directory back to
`.state/unkernel/instances/work/`.

The CLI stores each managed instance under `.state/unkernel/instances/NAME/`.
It sends management requests over a private Unix socket in that directory and
uses Unkernel's vsock terminal service for guest commands. The
`start-unkernel.sh` launcher uses its own single-guest disk in
`.state/unkernel/`.

### Full desktop

Use `--desktop` for a single XFCE desktop window and the X11
`desktop_execute` tool (screen, mouse and keyboard). Quit the running
Virland Unkernel session before changing modes.

```sh
scripts/start-unkernel.sh --desktop
python3 guest/unkernel/computer-use/smoke.py --desktop --url http://127.0.0.1:18081/mcp
```

In the default rootless mode, `browser_execute` and guest command execution
are available over MCP. The X11 desktop tool is available in full desktop
mode. Use the native windows for pointer and keyboard input in rootless mode.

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

**Boot.** The launcher pins the Unkernel SDK at `0.3.0-261202-b033dc7`.
Node starts its Linux kernel from
`guest/unkernel/node_modules/unkernel/dist/unkernel.wasm` with four guest
CPUs and 3 GiB of memory. The SDK's bundled initramfs mounts
`build/unkernel/computer-use-image/computer-use.ext4` as the read-only
`kwroot` disk. A small boot script sets up Unkernel's networking and enters
NixOS stage 2. The guest uses Unkernel's host DNS forwarder at `10.0.2.3`.

**Windows.** A guest systemd service starts the wland relay and the Computer
Use browser and command servers. In rootless mode, foot and Chromium connect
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

**MCP.** Computer Use runs as native NixOS services. The gateway on guest
port 8080 calls the browser and shell tools on guest loopback. Browser commands
drive the same Chromium profile through its loopback DevTools connection.
The Node launcher connects each Mac TCP listener to its guest port over vsock.

**State.** Both modes use the writable
`.state/unkernel/nixos-computer-use-data.img` in this checkout. It holds the
guest's writable overlay, including Chromium's profile and MCP session state
under `/var/lib/computer-use`. The systemd services see that directory at
`/data`. The host locks the disk while the guest is running. Rebuilding the
root image reuses the same data disk on the next launch.

**Rendering.** Unkernel can expose software Wayland buffers as shared views
to the Node compositor. The RGBA composition and the pipe to the macOS host
copy pixels. Virland's QEMU path implements its separate zero-copy
DMA-BUF/Metal transport.

## Rebuild and reuse the guest

```sh
scripts/build-unkernel-image.sh
```

The build stages the pinned Computer Use revision in `build/unkernel`,
applies the browser patch, and builds the NixOS closure into a new ext4
image. Use the `source` target to keep a generated checkout and get its
flake path. It exposes `nixosModules.default` for native services and
`nixosModules.docker` for the separate Docker deployment.

```sh
scripts/build-unkernel-image.sh source
scripts/build-unkernel-image.sh imageStream
```

The Docker target builds a Linux image stream at
`build/unkernel/computer-use-docker`. The desktop launcher logs guest startup
and port forwarding to `build/unkernel/guest.log`.
