#!/usr/bin/env bash
set -euo pipefail

if [[ ${1:-} == --help ]]; then
    printf 'Usage: %s [--desktop] [--mcp-port PORT] [--forward HOST_PORT:GUEST_PORT]...\n' "$0"
    exit
fi
preparation=''
case "${1:-}" in
    --prepare|--prepare-host|--prepare-minimal) preparation=$1; shift ;;
esac
platform=$(uname -sm)
if [[ "$platform" != 'Darwin arm64' && "$platform" != 'Linux x86_64' && "$platform" != 'Linux aarch64' ]]; then
    printf 'The Unkernel desktop launcher requires Apple Silicon macOS or x86-64/ARM64 Linux.\n' >&2
    exit 1
fi
if ! node=$(command -v node) || ! "$node" -e 'process.exit(typeof WebAssembly.Suspending === "function" ? 0 : 1)'; then
    printf 'Install Node.js 24.20 or newer with JSPI before starting the Unkernel desktop.\n' >&2
    exit 1
fi

root=$(cd "$(dirname "$0")/.." && pwd -P)
build="$root/build/unkernel"
state="$root/.state/unkernel"
runtime="$root/guest/unkernel"
default_image="$build/computer-use-image/computer-use.wasm"
image="${VIRLAND_GUEST_IMAGE:-$default_image}"
app="$build/Virland Unkernel.app"
binary="$app/Contents/MacOS/virland-unkernel-host"
host="$root/host/Sources"

if [[ "$preparation" != --prepare-host ]]; then
    if ! cmp -s "$runtime/package-lock.json" "$runtime/node_modules/.virland-lock.json"; then
        npm ci --prefix "$runtime" --ignore-scripts --no-audit --no-fund
        cp "$runtime/package-lock.json" "$runtime/node_modules/.virland-lock.json"
    fi
fi
if [[ "$preparation" != --prepare-host && "$preparation" != --prepare-minimal ]]; then
    if [[ "$image" == "$default_image" && ! -r "$image" ]]; then
        if ! command -v nix >/dev/null; then
            echo 'Supply a prebuilt --wasm-image, install Nix to build one, or use virland create NAME --minimal.' >&2
            exit 1
        fi
        "$root/scripts/build-unkernel-image.sh"
    fi
    if [[ ! -r "$image" ]]; then
        printf 'Could not read the Wasm guest image at %s\n' "$image" >&2
        exit 1
    fi
    if command -v nix >/dev/null; then
        nix --extra-experimental-features 'nix-command flakes' build --no-write-lock-file \
            "$root#desktopOperations" --out-link "$build/desktop-operations"
        desktop="$build/desktop-operations/desktop.mjs"
    else
        # A prebuilt image only needs one patched JS file from the locked
        # Computer Use source. Verify it before applying the same desktop patch.
        revision=$("$node" -p 'JSON.parse(require("node:fs").readFileSync(0)).nodes["computer-use"].locked.rev' < "$root/flake.lock")
        mkdir -p "$build"
        desktop="$build/desktop-$revision.mjs"
        if [[ ! -r "$desktop" || "$runtime/computer-use/browser.patch" -nt "$desktop" ]]; then
            tmp=$(mktemp -d "$build/desktop.XXXXXXXX")
            trap 'rm -rf "$tmp"' EXIT
            curl -fsSL "https://raw.githubusercontent.com/r33drichards/computer-use/$revision/images/browser/browser/desktop.js" -o "$tmp/desktop.js"
            "$node" -e '
                const sha = require("node:crypto").createHash("sha256").update(require("node:fs").readFileSync(process.argv[1])).digest("hex");
                if (sha !== "b9d7a45a1f4dd57366eb056d5a8513cab3fbd0eafb978f7c91182650a24650b7") throw new Error("Unexpected desktop.js contents");
            ' "$tmp/desktop.js"
            awk '/^diff --git / { include = /browser\/desktop.js/ } include' "$runtime/computer-use/browser.patch" |
                patch -s -F0 "$tmp/desktop.js"
            mv "$tmp/desktop.js" "$desktop"
            rmdir "$tmp"
            trap - EXIT
        fi
    fi
    ln -sfn "$desktop" "$runtime/node_modules/.virland-desktop.mjs"
fi

umask 077
if [[ "$platform" == Linux* ]]; then
    if [[ -n "$preparation" ]]; then exit; fi
    mkdir -p "$state"
    exec flock --nonblock --no-fork "$state/data.lock" "$node" "$runtime/guest.mjs" "$image" "$state" --headless "$@"
fi
mkdir -p "$app/Contents/MacOS"
sources=("$host/UnkernelHost/"*.swift)
rebuild=false
for source in "${sources[@]}"; do
    if [[ "$source" -nt "$binary" ]]; then rebuild=true; break; fi
done
if [[ ! -x "$binary" || "$rebuild" == true ]]; then
    temporary=$(mktemp "$app/Contents/MacOS/.host.XXXXXXXX")
    trap 'rm -f "$temporary"' EXIT
    swiftc -O "${sources[@]}" -o "$temporary"
    chmod u+x "$temporary"
    mv -f "$temporary" "$binary"
fi

cp "$host/UnkernelHost/Info.plist" "$app/Contents/Info.plist"

if [[ -n "$preparation" ]]; then exit; fi
mkdir -p "$state"
open --stderr "$build/guest.log" "$app" --args "$node" "$runtime/guest.mjs" "$image" "$state" "$@"
