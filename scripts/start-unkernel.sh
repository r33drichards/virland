#!/usr/bin/env bash
set -euo pipefail

if [[ ${1:-} == --help ]]; then
    printf 'Usage: %s [--desktop] [--mcp-port PORT] [--forward HOST_PORT:GUEST_PORT]...\n' "$0"
    exit
fi
preparation=''
case "${1:-}" in
    --prepare|--prepare-host) preparation=$1; shift ;;
esac
if [[ $(uname -sm) != 'Darwin arm64' ]]; then
    printf 'The Unkernel desktop launcher requires an Apple Silicon Mac.\n' >&2
    exit 1
fi
if ! node=$(command -v node) || ! "$node" -e 'process.exit(Number(process.versions.node.split(".")[0]) >= 24 ? 0 : 1)'; then
    printf 'Install Node.js 24 or newer before starting the Unkernel desktop.\n' >&2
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
    if [[ "$image" == "$default_image" && ! -r "$image" ]]; then "$root/scripts/build-unkernel-image.sh"; fi
    if [[ ! -r "$image" ]]; then
        printf 'Could not read the Wasm guest image at %s\n' "$image" >&2
        exit 1
    fi
    if ! cmp -s "$runtime/package-lock.json" "$runtime/node_modules/.virland-lock.json"; then
        npm ci --prefix "$runtime" --ignore-scripts --no-audit --no-fund
        cp "$runtime/package-lock.json" "$runtime/node_modules/.virland-lock.json"
    fi
    nix --extra-experimental-features 'nix-command flakes' build --no-write-lock-file \
        "$root#desktopOperations" --out-link "$build/desktop-operations"
    ln -sfn "$build/desktop-operations/desktop.mjs" "$runtime/node_modules/.virland-desktop.mjs"
fi

umask 077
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
