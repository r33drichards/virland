# Virland

Virland runs a NixOS computer-use guest on Unkernel's WebAssembly runtime.
Linux hosts (x86-64 and ARM64) and Apple Silicon Macs can stream the XFCE
desktop to Moonlight Web. Macs also support native Wayland app windows.
The full guest includes Chromium, a terminal and an MCP server.

## Install a binary release

Download the archive for your host and `SHA256SUMS` from
[GitHub Releases](https://github.com/r33drichards/virland/releases).
Each archive built from this revision contains the CLI, MCP and HTTP servers,
the pinned [Agentgateway fork](https://github.com/r33drichards/agentgateway/tree/7efefddd943d01bc74538cc9abf516e813caf4b9),
the clever-wasm host, Node.js, Sunshine, Moonlight Web and a minimal Linux guest.
Keep the extracted directory together. Neither Nix nor a compiler is needed
to run a release.

| Host | Archive |
| --- | --- |
| Linux x86-64 | `virland-linux-x64.tar.gz` |
| Linux ARM64 | `virland-linux-arm64.tar.gz` |
| macOS Apple Silicon | `virland-darwin-arm64.tar.gz` |

New instances use [clever-wasm](docs/clever-wasm.md) by default. On x86-64
Linux it requires AVX2, BMI1, BMI2, LZCNT and POPCNT. Choose
`--runtime node` on older CPUs. Existing instances keep their saved runtime.

For example, on x86-64 Linux with glibc, GNU coreutils and util-linux:

```sh
grep '  virland-linux-x64.tar.gz$' SHA256SUMS | sha256sum -c -
tar -xzf virland-linux-x64.tar.gz
export PATH="$PWD/virland-linux-x64/bin:$PATH"
virland --help
virland list
```

On macOS use `shasum -a 256` to compare the archive digest with
`SHA256SUMS`. The native window host is included. The macOS release is
ad-hoc signed and has no Apple notarization.

Use `virland-mcp` as the stdio command or `virland-http --port 8787`
with `VIRLAND_HTTP_TOKEN` set. These are shortcuts for `virland mcp` and
`virland http`. For a full desktop guest, supply `--wasm-image PATH` on
both Linux and macOS. Only the macOS Nix package bundles that image.

## Develop from a checkout

With Node.js 24.20+, npm and Nix, try a small Linux guest without building NixOS.
The launcher builds the native helper on first start. To try the minimal
guest without Nix, add `--runtime node` to the create command.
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

### Choose a runtime

The default clever-wasm host compiles the kernel on first boot and reuses
the code across instances. It supports 1–16 vCPUs and 32–4095 MiB of RAM.
On Linux it also [compiles guest applications](docs/clever-wasm.md#guest-applications-on-linux)
on supported CPUs. Start the listener with `VIRLAND_LINUX_KWEMU_JIT=0`
to use the guest interpreter while keeping the kernel JIT.

To switch an existing guest, wake it first if hibernated, then stop it.
The writable disk works with either runtime. A memory checkpoint must
resume with the runtime that saved it.

```sh
scripts/virland update dev --runtime clever-wasm
scripts/virland start dev
scripts/virland exec dev -- uname -a
scripts/virland stop dev
scripts/virland update dev --runtime node
```

For the CLI and helper together, use `nix build .#virland`.
See [runtime comparisons and limitations](docs/clever-wasm.md) for the
desktop guest, switching runtimes and reproducing the measurements.

## Run Computer Use

Install with `nix profile add .#virland` or use `scripts/virland` directly.
On Linux, choose a published GHCR tag matching your Virland version (replace
`v0.4.0` below). The Nix package includes the pull tools. From a checkout or binary archive,
install [crane](https://github.com/google/go-containerregistry/tree/main/cmd/crane)
and have Bash and tar on PATH. Pulling a guest works without a Docker daemon.
On macOS the Nix package bundles the guest, so you can omit `--image`.

```sh
virland create work --image ghcr.io/r33drichards/virland/computer-use:v0.4.0 --headless --idle-timeout 10m
virland start work --on-demand
virland list
```

Virland pins the resolved digest and caches the guest locally. Use
`virland update work --image REF` on a stopped instance to select a new version.
For a local build, use `--wasm-image /path/to/computer-use.wasm` instead.
Building with `nix build .#unkernelImage` requires an `aarch64-linux` builder.

With `--on-demand`, the first request to the URL from `list` boots the guest.
To make its tools available through [the shared MCP connection](#mcp-over-stdio),
run `virland start work` or call the host `start` tool. After ten idle minutes
Virland saves RAM to disk and exits the VM process. A small per-instance
listener stays on loopback to resume the guest on the next direct request.

## Stream the desktop in a browser

Virland binary releases and the Nix package include
[Sunshine](https://github.com/SunshineStream/Sunshine) and
[Moonlight Web](https://github.com/MrCreativ3001/moonlight-web-stream).
Both services run inside the full guest. No Docker, host screen access
or separate streaming install is required. From a source checkout,
the first web-enabled start uses Python 3.9+ and curl to prepare the
same verified bundle, then reuses it offline.

Enable streaming on a stopped full guest or add `--web-port 18082` at creation.

```sh
virland update work --desktop --headless --web-port 18082
virland start work --on-demand
```

Open [the desktop](http://127.0.0.1:18082/desktop) in Chrome or Edge.
Virland pairs the client automatically. One tab controls the full XFCE
session. Closing it leaves guest applications running. Keep this loopback
port private because anyone who can reach it can control the guest.

See the [Unkernel guide](docs/unkernel.md#moonlight-web-desktop) for
remote access, requirements, migration and troubleshooting.

## Manage Virland from MCP or HTTP

Run `virland mcp` for one connection to the host and all running MCP-enabled
guests. Choose [stdio](#mcp-over-stdio) (default) or
[Streamable HTTP](#mcp-over-streamable-http) with bearer authentication.
The separate REST API serves host operations. All three interfaces can
manage minimal guests, which have no built-in MCP server.

Binary archives built from this revision and the Nix package include the
gateway and Node dependencies. From a checkout, prepare them once with
Node.js, npm, Git, Nix, a C/C++ toolchain, CMake and Perl.

```sh
npm ci --prefix guest/unkernel --ignore-scripts
scripts/prepare-agentgateway.sh
```

The script builds the fork revision pinned in `flake.lock`. To use an existing
build of that fork, set `VIRLAND_AGENTGATEWAY` to its executable path.
`virland mcp --host-only` and `virland http` work without the gateway.

Set `VIRLAND_STATE_DIR` consistently if you override the default registry.
Only grant access to trusted clients. They can run commands inside guests,
select host image paths, restore disks and archive instances.

### Check capacity before provisioning

Call `host_resources` over stdio or `virland.host_host_resources` over
Streamable HTTP with `{}`. You can also run `virland host_resources` or
send `POST /v1/host_resources` with `{}`. The snapshot reports CPU capacity
and sampled usage in cores, memory and state filesystem space in MiB, and
configured totals for running guests in this registry. Check it before
creating or starting guests. Leave room for the host, disk growth and sleeping
guests that may wake. These figures are advisory and reserve no capacity.

CPU usage covers about 250 ms. Check `usageScope` for cgroup or system usage.
Capacity reflects available parallelism and visible Linux cgroup v2 quotas.
Memory headroom uses Linux MemAvailable or OS free memory, capped by visible
cgroup v2 limits minus current charges. Used memory is capacity minus headroom,
so charged cache can count as used. Guest allocations can overlap measured
usage. Avoid subtracting them again from available memory. Disk availability
excludes reserved blocks. Images on other filesystems need separate checks.

### MCP over stdio

Configure a single MCP server. Use an absolute path to `scripts/virland` for
a checkout or the following configuration for an installed CLI.

```json
{
  "mcpServers": {
    "virland": { "command": "virland", "args": ["mcp"] }
  }
}
```

1. Call `host_resources` and `list` to check capacity and existing instances.
2. Use `create` for a new instance and `start` with `{"name":"work"}` to boot
   or resume it. Allow up to five minutes per request for an image download
   or cold boot in the client's timeout settings.
3. Refresh `tools/list` on `notifications/tools/list_changed`. Once the guest
   MCP server is ready, tools such as `work_run_js` appear alongside the host
   tools. Clients that ignore notifications can request the list again on
   the same connection. Guest tools disappear on stop or hibernation.

Discovery checks the registry every second and skips sleeping and on-demand
guests until they are running. The URLs from `list` still work for direct
guest access. Wait for a stopped guest's tools to disappear before reusing
its name. Closing stdio shuts down the private local gateway and leaves the
VMs running.

For MCP-JS tasks, negotiate protocol `2025-11-25` with
`"capabilities":{"extensions":{"io.modelcontextprotocol/tasks":{}}}`.
Pass the returned `taskId` unchanged to `tasks/get` or `tasks/cancel` on the
same connection. The gateway uses the guest prefix to route task requests.

### Direct downstream tools (no code mode)

Use `virland mcp --tool-mode direct` to expose the guest's downstream MCP
servers as ordinary tools instead of `run_js`. Code mode remains the default;
`--tool-mode code` selects it explicitly. For a stdio client:

```json
{
  "mcpServers": {
    "virland": { "command": "virland", "args": ["mcp", "--tool-mode", "direct"] }
  }
}
```

For Streamable HTTP, add `--tool-mode direct` to the `virland mcp --transport
http` command below. Authentication, host operations and dynamic guest discovery
are unchanged. `--host-only` cannot be combined with `--tool-mode`.

For a guest named `work`, tools include `work_browser_browser_execute`,
`work_browser_desktop_execute`, `work_exec_exec` and `work_exec_stream_logs`.
Pass the downstream tool's JSON arguments directly; schemas, structured results,
images and tool errors travel through MCP, without JavaScript or instructional
stubs. The guest name and downstream server name distinguish tools across guests.

This requires a guest image built from this revision or newer. Rebuild/update
older guests before using direct mode; they do not expose the new endpoint and
are skipped in direct-mode discovery. There is no fallback to `run_js`. Custom
guest images must provide their own `/direct/mcp` endpoint to participate.
The existing guest URL ending in `/mcp` continues to provide code mode; replace
that path with `/direct/mcp` to access downstream tools directly. Both endpoints
share the same forwarded port and can be used by separate clients at the same time. Direct mode
does not run MCP-JS policies: it grants the native browser/exec tools to the same
trusted clients, so it is not a more restricted execution sandbox.

### MCP over Streamable HTTP

Generate a random token once and give the same value to Virland and your
MCP client through their environments. For example, in a local shell with
OpenSSL installed, start the server in the background and launch your
client from that shell.

```sh
export VIRLAND_MCP_TOKEN="$(openssl rand -hex 32)"
virland mcp --transport http --port 8788 &
mcp_pid=$!
```

The bundled Agentgateway listens on `http://127.0.0.1:8788/mcp` by default.
The server requires `VIRLAND_MCP_TOKEN` at startup. Send
`Authorization: Bearer <token>` on every POST, GET event stream and DELETE.
For Codex, use the following entry in `config.toml`.

```toml
[mcp_servers.virland]
url = "http://127.0.0.1:8788/mcp"
bearer_token_env_var = "VIRLAND_MCP_TOKEN"
tool_timeout_sec = 300
```

HTTP exposes Agentgateway's `virland.host_` prefix on host tools. Call
`virland.host_list`, `virland.host_create` and `virland.host_start` to manage
instances. Guest tools such as `work_run_js` keep their names. Use the same
tool-list refresh and MCP-JS task negotiation described above. The session
ID stays valid across guest changes. A server restart requires a new session.

The token grants all host and guest tools to its holder. Keep tokens out of
URLs and logs. To rotate, stop the server with `kill "$mcp_pid"`, change the
token in both environments and restart the server. `VIRLAND_HTTP_TOKEN`
applies only to the REST API.

#### Remote MCP access

Use `--bind` (also `--bind-address`) to listen on a specific IPv4 or IPv6
address assigned to the Virland host. For direct HTTPS, provide a PEM
certificate chain and private key. For example, if `virland.example.com`
resolves to the host's `192.168.1.50` and the certificate covers that name,
run the following with `VIRLAND_MCP_TOKEN` set.

```sh
virland mcp --transport http --bind 192.168.1.50 --port 8788 \
  --tls-cert /path/to/fullchain.pem --tls-key /path/to/privkey.pem
```

On the client, set the same token and change the URL in the Codex entry to
`https://virland.example.com:8788/mcp`. The client must trust the certificate
issuer. Restrict the port to trusted clients in the host firewall. Only the
shared MCP listener changes address. Guest endpoints stay on loopback.

Use `0.0.0.0` or `::` to listen on all interfaces of the selected address
family. Connect to a reachable hostname or IP, with brackets around IPv6
addresses in URLs. Without TLS, HTTP sends the token and tool data in cleartext.
Use plain HTTP only over loopback or an encrypted private network. Native MCP
clients can omit `Origin`. Remote listeners reject browser origins other than
the exact configured IP origin, and wildcard listeners reject all origins.

### Local HTTP

Generate a token in your shell, then start the server on IPv4 loopback.
The default port is 8787. Every request requires the bearer token.

```sh
export VIRLAND_HTTP_TOKEN="$(node -p "require('node:crypto').randomBytes(32).toString('hex')")"
scripts/virland http --port 8787 &
server_pid=$!
```

After the listening message, use the same shell to discover operations and
invoke one. Each POST body is the same object passed as MCP tool arguments.

```sh
api=http://127.0.0.1:8787/v1
curl -H "Authorization: Bearer $VIRLAND_HTTP_TOKEN" "$api"
curl -H "Authorization: Bearer $VIRLAND_HTTP_TOKEN" --json '{}' "$api/list"
curl -H "Authorization: Bearer $VIRLAND_HTTP_TOKEN" --json '{"name":"dev"}' "$api/inspect"
kill "$server_pid"
unset VIRLAND_HTTP_TOKEN
```

`host_resources`, `list`, `inspect`, `snapshots` and `windows` return a JSON `result`.
Other operations return `stdout`, `stderr` and `code`. Failures include
`error` and set MCP `isError` or a non-2xx HTTP status. HTTP bodies are
limited to 64 KiB. Each server call buffers up to 8 MiB per output stream.
For `exec` and `open`, pass an argument array such as
`{"name":"dev","argv":["uname","-m"]}`. Use the CLI for streaming stdin
and interactive terminals.

### Shared interface definition

[The IDL](guest/unkernel/idl.mjs) uses JSON Schema fields with CLI metadata.
It generates command parsing, help, MCP tool discovery and HTTP operations
at runtime. Use `scripts/virland create --help` to see the generated options.
To add an operation, declare it in `operations` and implement its behavior
in [cli.mjs](guest/unkernel/cli.mjs). Each server call runs the same command
in an isolated child process. Mark CLI-only commands or options with
`local: true`. Run `node --test guest/unkernel/test-interfaces.mjs scripts/test-hibernate.mjs scripts/test-gateway.mjs`
to check interface parity, the guest lifecycle and gateway discovery.

## Build and publish binaries

Branches under `release/` and pull requests changing the helper or release
scripts run the builds and tests without publishing.
Pushing any Git tag triggers [the release workflow](.github/workflows/release-binaries.yml).
Native runners build and unpack each archive, exercise all three commands,
and test guest discovery, task routing and the guest lifecycle. Once all
targets pass, the workflow creates or updates the GitHub Release for that
tag with the archives and SHA-256 checksums. Rerunning a tag replaces
matching release assets.

To reproduce a build locally, install Node.js 24.22.3 with npm, Git, Nix,
Clang, a C++ toolchain, CMake, Perl, OpenSSL, curl, patch and tar. Nix supplies
the pinned Rust toolchain, vendored dependencies and CleverLang compiler.
The binaries link against host libraries. On macOS install the Xcode
command-line tools for Swift. Run these commands from the repository root.

```sh
scripts/build-release.sh
scripts/test-release.sh
```

The archive for your current platform is in `build/release/`. The test
uses a temporary registry and the bundled minimal guest.
