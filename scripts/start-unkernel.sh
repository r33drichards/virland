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
image="$build/computer-use-image/computer-use.ext4"
app="$build/Virland Unkernel.app"
binary="$app/Contents/MacOS/virland-unkernel-host"
host="$root/host/Sources"

if [[ "$preparation" != --prepare-host ]]; then
    if [[ ! -r "$image" ]]; then "$root/scripts/build-unkernel-image.sh"; fi
    if ! cmp -s "$runtime/package-lock.json" "$runtime/node_modules/.virland-lock.json"; then
        npm ci --prefix "$runtime" --ignore-scripts --no-audit --no-fund
        cp "$runtime/package-lock.json" "$runtime/node_modules/.virland-lock.json"
    fi
fi

umask 077
mkdir -p "$app/Contents/MacOS"
sources=("$host/UnkernelHost/main.swift" "$host/VgpuHost/CompositorWindow.swift" "$host/VgpuHost/KeyMap.swift")
if [[ ! -x "$binary" || ${sources[0]} -nt "$binary" || ${sources[1]} -nt "$binary" || ${sources[2]} -nt "$binary" ]]; then
    temporary=$(mktemp "$app/Contents/MacOS/.host.XXXXXXXX")
    trap 'rm -f "$temporary"' EXIT
    swiftc -O "${sources[@]}" -o "$temporary"
    chmod u+x "$temporary"
    mv -f "$temporary" "$binary"
fi

cat > "$app/Contents/Info.plist" <<'PLIST'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "https://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
    <key>CFBundleIdentifier</key><string>org.virland.unkernel</string>
    <key>CFBundleName</key><string>Virland Unkernel</string>
    <key>CFBundleExecutable</key><string>virland-unkernel-host</string>
    <key>CFBundlePackageType</key><string>APPL</string>
    <key>CFBundleVersion</key><string>1</string>
</dict>
</plist>
PLIST

if [[ -n "$preparation" ]]; then exit; fi
mkdir -p "$state"
open --stderr "$build/guest.log" "$app" --args "$node" "$runtime/guest.mjs" "$image" "$state" "$@"
