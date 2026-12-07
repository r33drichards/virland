# Virland

Virland runs the Computer Use NixOS guest on Unkernel's WebAssembly runtime.
Guest Wayland apps appear in native macOS windows. The guest includes Chromium,
a terminal, and a Computer Use MCP server.

## Get started

Use an Apple Silicon Mac with Nix and an `aarch64-linux` builder. From a
checkout, install the CLI and start a guest.

```sh
nix profile add .#virland
virland create work
virland start work
virland list
```

`virland list` prints the MCP endpoint. Use `virland open work chromium` to open
Chromium and `virland exec work -t` to connect to a guest shell.

## Guest images and snapshots

The flake builds `computer-use.wasm`, a WebAssembly kernel with the read-only
NixOS filesystem embedded in a custom section. Each instance has a separate
file-backed writable disk. Snapshots bundle the Wasm image, the writable
disk, and a manifest with the disk's size, SHA-256, and format version.

```sh
virland stop work
virland snapshot work before-update
virland restore work before-update --as work-copy
virland start work-copy
```

See the [Unkernel guide](docs/unkernel.md) for instance management, display and
network settings, and recovery from portable and legacy backups.
