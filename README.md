# Virland

Virland runs a NixOS computer-use guest on Unkernel's WebAssembly runtime.
Linux hosts (x86-64 and ARM64) run headless. Apple Silicon Macs can also
show guest Wayland apps in native windows. The full guest includes Chromium,
a terminal and an MCP server.

## Develop from a checkout

With Node.js 24.20+ and npm, try a small Linux guest without building NixOS.
Linux needs util-linux (`flock`) and GNU coreutils. On macOS install the Xcode
command-line tools.

```sh
scripts/virland create dev --minimal --cpus 2 --memory-mib 512 --idle-timeout 2m
scripts/virland start dev --on-demand
scripts/virland exec dev -- uname -m
scripts/virland hibernate dev
scripts/virland list
scripts/virland exec dev -t
```

The bundled BusyBox guest runs commands as root, persists files under
`/data`, and has no desktop or built-in MCP server. Run
`node --test scripts/test-hibernate.mjs` to exercise hibernation, HTTP and TCP
wake-up with temporary guest services.

## Run Computer Use

Install with `nix profile add .#virland` or use `scripts/virland` directly.
On Linux, supply a prebuilt Virland image. On macOS the flake bundles it, so
omit `--wasm-image`. Building `nix build .#unkernelImage` on either platform
requires an `aarch64-linux` builder for the guest.

```sh
virland create work --wasm-image /path/to/computer-use.wasm --headless --idle-timeout 10m
virland start work --on-demand
virland list
```

Point your MCP client at the URL from `list`. The first request boots the
guest. After ten idle minutes Virland saves RAM to disk and exits the VM
process. A small per-instance listener stays on loopback to resume the guest
on the next request. `virland start work` wakes it immediately.

See the [Unkernel guide](docs/unkernel.md) for lifecycle commands, desktop
settings, disk snapshots and recovery.
