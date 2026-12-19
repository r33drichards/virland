# Running Virland with clever-wasm

New managed guests use clever-wasm, a native Wasm JIT. Node still runs
the CLI, supervisor, desktop and MCP integrations. Use `--runtime node`
to run the guest through the Unkernel SDK and V8. Upgrades preserve the
runtime of existing instances, including older V8 guests.

## Try it

From the checkout, follow the [minimal guest example](../README.md#develop-from-a-checkout).
For a full desktop, use the same Virland Wasm image you use with Node.

```sh
scripts/virland create desktop-cw --headless --web-port 18100 \
  --wasm-image /path/to/computer-use.wasm
scripts/virland start desktop-cw --on-demand
scripts/virland exec desktop-cw -- uname -a
scripts/virland windows desktop-cw
scripts/virland hibernate desktop-cw
scripts/virland exec desktop-cw -- uptime
scripts/virland stop desktop-cw
```

Open `http://127.0.0.1:18100/desktop` while the instance is running. You can
also pass [a registry image](unkernel.md#registry-images). The macOS Nix
package includes a guest image. Building that package needs an ARM64 Linux
builder. Building the helper alone on a Mac only needs macOS.
The Linux builder stages the filesystem so files whose names differ
only by case stay distinct on a Mac with case-insensitive storage.

```sh
nix build .#virland
result/bin/virland create demo --minimal
result/bin/virland start demo
result/bin/virland exec demo -- uname -a
result/bin/virland stop demo
```

To switch an existing instance, wake it first if it is sleeping, then
shut it down. The writable disk and stopped disk snapshots work across
runtimes. In-memory checkpoints belong to the runtime that saved them.

```sh
scripts/virland update desktop-cw --runtime node
scripts/virland start desktop-cw
scripts/virland stop desktop-cw
scripts/virland update desktop-cw --runtime clever-wasm
```

## What changes

* Nix builds [clever-wasm v0.1.1](https://github.com/cleverlang/clever-wasm/releases/tag/v0.1.1)
  from source with the pinned [CleverLang v0.3.3](https://github.com/cleverlang/cleverlang/releases/tag/v0.3.3)
  compiler. The standard Nix package and binary archives ship the helper
  and its license. The compiler is only needed at build time.
  The previous `virlandWithClever` flake output aliases `virland`. A custom
  `VIRLAND_CLEVER_WASM` must point to an absolute path to Virland's
  `virland-clever-wasm` helper. The upstream command lacks this protocol.
* The helper runs the kernel, vCPUs and devices in a separate process.
  It maps the kernel prefix of the guest image and reads the embedded
  EROFS disk directly. The worker uses the SDK's vsock implementation for
  commands, PTYs, port forwarding and Wayland. Display updates use copied
  buffers. The native host has no shared `kwshm` adapter.
  Upstream's [kwemu host JIT](https://github.com/cleverlang/clever-wasm/blob/v0.1.1/jit/unkernel_host.c)
  accelerates guest user programs on Apple Silicon. Virland enables
  guest compilation by default on supported Linux hosts too.
* The code cache lives in `clever-wasm/` under the [Virland state directory](unkernel.md#manage-instances-from-the-host).
  It separates single-CPU and SMP kernels, host features and JIT builds.
  Linux distinguishes ARM64 SHA3 and LSE support, and the selected x86-64
  AVX-512 mode. This also applies when guest compilation is disabled.
  Each boot logs the cache status, open time and compile time to
  `instances/NAME/guest.log`. Even a warm boot starts Linux from scratch.
  A resume instead restores RAM and keeps the Linux boot ID.
* The native host accepts 1–16 CPUs and 32–4095 MiB. Use at least 2 GiB
  for the desktop examples. Keep the guest image and disk in place while
  hibernated. The native host checks their file identities at resume.
  Replacing either file, even with a copy, can invalidate the checkpoint.
  For the sparse RAM file, Virland checks a SHA-256 digest covering the
  file length and the offsets and contents of nonzero blocks. It skips
  holes reported by `SEEK_DATA` and reads the full file if the filesystem
  cannot report them. Keep the code cache and guest state private.
  Use trusted guest images.

## Guest applications on Linux

The kernel JIT runs on ARM64 and x86-64 Linux. The guest JIT accelerates
a different part of the system. Unkernel's kwemu
translator turns frequently executed parts of AArch64 programs into small
Wasm modules. The helper compiles those modules into host instructions
and installs them in the calling vCPU's function table.

On x86-64 the [kernel compiler](https://github.com/cleverlang/clever-wasm/blob/v0.1.1/src/ir_x86_64.clvr)
uses AVX2, BMI1, BMI2, LZCNT and POPCNT instructions. The helper checks
for these features before starting a kernel. A VM must expose them to
Linux. On an older processor use `--runtime node`. AVX-512 is optional.

Use an isolated instance to try it with a trusted image.

```sh
nix build .#virland
result/bin/virland create jit-demo --minimal --cpus 1 --memory-mib 256
result/bin/virland start jit-demo
result/bin/virland exec jit-demo -- awk 'BEGIN { for (i=1; i<=50000; i++) n=(n+i)%1000003; print n }'
result/bin/virland hibernate jit-demo
result/bin/virland stop jit-demo
```

To disable just the Linux guest JIT, use
`VIRLAND_LINUX_KWEMU_JIT=0 result/bin/virland start jit-demo`. This also
works with `start --on-demand`. The listener keeps that setting through
wake-ups. Stop it and start again without the flag to switch back.
Each mode has a separate kernel cache. Guest code stays in memory and
is compiled again after resume. Check `instances/NAME/guest.log` for
`clever-wasm: kwemu JIT` or `clever-wasm: kwemu interpreter`. Hibernation
also logs the number of guest regions compiled and rejected since launch.

* **ARM64 Linux** uses the upstream ARM64 region compiler and its
  background optimizer. Each region owns whole pages. The helper writes
  the code, synchronizes the instruction cache, changes the pages to
  read-only executable and then publishes the entry point. CPUs without
  LSE atomics, floating point or Advanced SIMD use the interpreter.
* **x86-64 Linux** uses clever-wasm's x86-64 compiler for independent
  memory32 regions. Each vCPU has a compiler thread with a larger stack
  than a kernel fiber. The SMP guest uses the kernel's existing atomic
  operations for loads, stores, fences and read-modify-write instructions.
  Unsupported regions, including those that call other regions, return
  to interpretation. There is no second optimization tier on this path.
  Kernel compilation is still single-threaded on x86-64.

Both bridges check whether the host permits executable anonymous memory.
A rejected guest region leaves the existing table entry intact. The
guest interpreter remains available if the kernel can run but the
guest JIT cannot.
The x86-64 build tests ordinary and typed indirect calls, replacement,
release, atomics and memory traps. This integration relies on the
v0.1.1 VM layout and calling conventions. Its C code is outside the
CleverLang compiler's verification boundary.

### Compare the Linux modes

```sh
export VIRLAND_CLI="$PWD/result/bin/virland"
node scripts/benchmark-runtime.mjs --kwemu --runs 7
node scripts/benchmark-runtime.mjs --kwemu --runs 5 --cpus 4 --memory-mib 3072 \
  --wasm-image /path/to/computer-use.wasm
```

Both modes use the same clever-wasm helper. The benchmark alternates
their order and gives each sample a fresh state directory. It checks the
output of a 50,000-iteration AWK calculation and a 4 MiB gzip round trip
after the warm boot. These timings include the host CLI and guest process
startup. For systemd images, the benchmark waits for services to settle
outside the timed wake-up command. It also checks that the boot ID
survives hibernation and that kwemu actually compiled regions.

### ARM64 Linux measurements

The table shows median times in milliseconds on an ARM64 Linux 6.12.61 VM
with six vCPUs and 8 GiB of RAM on an Apple M3. The CLI used Node 24.20.0.
BusyBox used one vCPU and 256 MiB for seven pairs. The NixOS desktop used four vCPUs
and 3 GiB for five pairs. Cold start, restart and resume end at the first
successful `uname -m`. Both modes compile the kernel with clever-wasm.

| Guest | Guest JIT | Cold start | Restart | AWK | gzip | Hibernate | Resume |
| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: |
| BusyBox | Off | 1,271 | 214 | 1,483 | 1,496 | 148 | 167 |
| BusyBox | On | 1,290 | 215 | 368 | 214 | 150 | 170 |
| NixOS | Off | 11,555 | 9,265 | 328 | 799 | 1,929 | 688 |
| NixOS | On | 8,089 | 6,256 | 174 | 222 | 1,581 | 579 |

The desktop reached the first command sooner in all five pairs.
Median cold start fell 30% and restart fell 32%. Kernel compilation
alone took 1,079 ms with the guest JIT off and 1,134 ms with it on.
The guest JIT helped with the work the desktop runs during startup.
BusyBox startup varied little, while its AWK and gzip jobs ran 4.0×
and 7.0× as fast. The guest images ship different versions of these
utilities, so compare the two modes within each image.

Development tests on x86-64 used QEMU on the ARM64 Linux VM. The release
workflow also tests the archive on native x86-64 Linux. These are
correctness tests. Native Intel and AMD performance remains unmeasured.

## macOS measurements

These are median times in milliseconds on an eight-core Apple M3 running
macOS 15.0. Both runtimes used the packaged CLI with Node 24.20.0 and the
same kernel from Virland `259d3c8`. Each BusyBox row covers seven runs with
one vCPU and 256 MiB of RAM. Each NixOS row covers five runs with four vCPUs
and 3 GiB. Startup ends when `uname -m` returns. Compile time is included.

| Guest | Runtime | Kernel compile | Cold start | Restart | Hibernate | Resume |
| --- | --- | ---: | ---: | ---: | ---: | ---: |
| BusyBox | Node | — | 520 | 493 | 158 | 360 |
| BusyBox | clever-wasm | 825 | 1,364 | 293 | 171 | 250 |
| BusyBox | clever-wasm, serial | 4,429 | 4,978 | 293 | 169 | 251 |
| NixOS | Node | — | 12,371 | 12,137 | 755 | 1,216 |
| NixOS | clever-wasm | 1,040 | 7,897 | 6,344 | 884 | 562 |
| NixOS | clever-wasm, serial | 5,514 | 12,379 | 6,152 | 789 | 557 |

For the NixOS desktop, clever-wasm reduced time to the first command by
36%, restart time by 48% and resume time by 54% compared with Node.
Saving the checkpoint took 129 ms longer. The helper compiled 17,174 of
17,177 defined functions to native code for this multi-CPU guest.

For a one-off BusyBox command, Node won by 844 ms. Parallel compilation
made the first clever-wasm boot 3.65× as fast as using one compiler
thread. Restarts mapped the compiled kernel in 1.7 ms and reached the
command 41% sooner than Node.

## Reproduce the comparison

The [upstream benchmark](https://github.com/cleverlang/clever-wasm/blob/v0.1.1/BENCHMARKS.md)
reports a 13.5× reduction in geometric mean compile time with lazy
compilation on 152 workloads. The separate 5.9 s to 1.7 s Unkernel result
compares serial and parallel compilation on an M5 Max. The
[v0.1.1 ARM64 JIT](https://github.com/cleverlang/clever-wasm/blob/v0.1.1/jit/jit_host.c#L321-L347)
limits lazy compilation to 8,192 functions. Virland's single-CPU kernel
already has 15,849 defined functions. On the M3, the host compiles it with
eight threads before writing its reusable code cache. The
[x86-64 JIT](https://github.com/cleverlang/clever-wasm/blob/v0.1.1/jit/jit_host_x86_64.c#L185-L210)
ignores the thread setting, so the benchmark skips `--serial` there.

```sh
mkdir -p build
nix build .#virland -o build/virland
export VIRLAND_CLI="$PWD/build/virland/bin/virland"
node scripts/benchmark-runtime.mjs --runs 7 --serial
mkdir -p build/unkernel
nix build .#unkernelImage -o build/unkernel/computer-use-image
export IMAGE="$PWD/build/unkernel/computer-use-image/computer-use.wasm"
node scripts/benchmark-runtime.mjs --runs 5 --serial --cpus 4 --memory-mib 3072 \
  --wasm-image "$IMAGE"
```

The script alternates the order of the runtimes. Each sample gets a fresh
state directory. With the on-demand listener already running, it times
`virland exec bench -- uname -m` through the first boot, a restart after
`stop`, and a resume after `hibernate`. It times the save separately and
checks the boot ID across resume. Cold means a new data disk and empty
Virland code cache. The host filesystem cache stays intact. Builds,
downloads, supervisor startup and browser launch are outside the timed
command. The optional serial mode sets `CW_JIT_THREADS=1` for clever-wasm.

The NixOS results include disk I/O and runtime changes. On a fresh boot
and a restart, the Node worker hashes the 2.7 GiB root filesystem and
serves blocks over loopback HTTP. The native helper reads them directly.
In five separate pairs of calls to `openGuestImage`, opening the image with
hashing took a median 3,082 ms. Passing the previous root identity, as
on an unchanged Node resume, took 7 ms. Only the clever-wasm rows expose
kernel compilation as a separate timing.

## Run the tests

Use `VIRLAND_CLI` and `IMAGE` from the comparison commands above, or set
them to the absolute paths of an existing CLI and desktop image.

```sh
export VIRLAND_TEST_RUNTIME=clever-wasm
node --test --test-concurrency=1 scripts/test-clever-wasm.mjs scripts/test-hibernate.mjs
scripts/test-unkernel.sh "$VIRLAND_CLI" "$IMAGE"
scripts/test-guest-mcp.sh "$IMAGE"
```

The Node tests use the minimal guest. The shell scripts also need jq, curl
and Python 3. They verify desktop snapshots, live windows, keyboard input
after resume and the code and direct MCP endpoints.

On Linux the Node suite also switches between guest JIT and interpreter
across hibernation, using both one and two vCPUs. The shell tests exercise
the default guest JIT with the desktop image on supported Linux hosts.
