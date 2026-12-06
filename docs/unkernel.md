# NixOS with Unkernel on macOS

Virland can open NixOS Wayland apps in separate macOS windows. The guest
includes a foot terminal, Chromium, `htop`, and a Computer Use MCP server.

## Install

Use an Apple Silicon Mac with Nix configured with an `aarch64-linux` builder.
The flake packages the CLI, native Mac app, Node dependencies, and NixOS
guest image. The first build downloads Linux packages and writes a
multi-gigabyte ext4 image.

```sh
nix profile add github:r33drichards/virland#virland
virland list
```

Use `nix run github:r33drichards/virland#virland -- list --json` to run
the CLI directly from the flake.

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
default. Pass `--headless` to `create` to run its services without displaying
those windows. Use `list --json` or `inspect` to look up endpoints and state
paths programmatically.

`exec` runs as the guest's `computer-use` account and returns the command's
exit status. It streams piped input and keeps stdout and stderr separate.
`-t` starts an interactive terminal. Pass `--user root` to run as guest
root and `--cwd` to set the working directory.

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

**Boot.** The launcher pins the Unkernel SDK at `0.3.0-261202-b033dc7` and
starts its Linux kernel from `unkernel.wasm`. The default guest has four
CPUs and 3 GiB of memory. The SDK's bundled initramfs mounts
`computer-use.ext4` from the flake as the read-only `kwroot` disk. A
small boot script sets up Unkernel's networking and enters NixOS stage 2.
The guest uses Unkernel's host DNS forwarder at `10.0.2.3`.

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

**State.** Each instance has a writable `nixos-computer-use-data.img` in
its state directory. It holds the guest overlay, including Chromium's profile
and MCP session state under `/var/lib/computer-use`. The systemd services see
that directory at `/data`. The host locks the disk while the guest is running.
Installing an updated flake reuses the disk when you next start the instance.

**Rendering.** Unkernel can expose software Wayland buffers as shared views
to the Node compositor. The RGBA composition and the pipe to the macOS host
copy pixels. Virland's QEMU path implements its separate zero-copy
DMA-BUF/Metal transport.

## Rebuild and reuse the guest

The root flake fetches the pinned Computer Use source, applies the browser
patch, and builds the NixOS closure into an ext4 image. It exposes
`nixosModules.default` for native services and `nixosModules.docker` for
the separate Docker deployment. Build either artifact from a checkout.

```sh
nix build .#unkernelImage
nix build .#packages.aarch64-linux.imageStream
```

The source launcher uses `scripts/build-unkernel-image.sh` to link the
image into `build/unkernel`. It logs guest startup and port forwarding
to `build/unkernel/guest.log`. Managed instances log to `guest.log` in
their own directories.
