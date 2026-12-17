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
On Linux, choose a published GHCR tag matching your Virland version (replace
`v0.1.0` below). The Nix package includes the pull tools. From a checkout,
install [crane](https://github.com/google/go-containerregistry/tree/main/cmd/crane)
and have Bash and tar on PATH. Pulling a guest works without a Docker daemon.
On macOS the flake bundles the guest, so you can omit `--image`.

```sh
virland create work --image ghcr.io/r33drichards/virland/computer-use:v0.1.0 --headless --idle-timeout 10m
virland start work --on-demand
virland list
```

Virland pins the resolved digest and caches the guest locally. Use
`virland update work --image REF` on a stopped instance to select a new version.
For a local build, use `--wasm-image /path/to/computer-use.wasm` instead.
Building with `nix build .#unkernelImage` requires an `aarch64-linux` builder.

Point your MCP client at the URL from `list`. The first request boots the
guest. After ten idle minutes Virland saves RAM to disk and exits the VM
process. A small per-instance listener stays on loopback to resume the guest
on the next request. `virland start work` wakes it immediately.

See the [Unkernel guide](docs/unkernel.md) for lifecycle commands, desktop
settings, disk snapshots and recovery.
