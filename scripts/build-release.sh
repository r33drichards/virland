#!/usr/bin/env bash
# Build on the target host so Swift, Node and the launcher share an architecture.
set -euo pipefail
umask 022
cd "$(dirname "$0")/.."
target=$(node -p 'process.platform + "-" + process.arch')
case "$target:$(uname -sm)" in
    'linux-x64:Linux x86_64'|'linux-arm64:Linux aarch64'|'darwin-arm64:Darwin arm64') ;;
    *) echo "Unsupported or mismatched host and Node: $target" >&2; exit 1 ;;
esac
node -e 'if (typeof WebAssembly.Suspending !== "function") throw Error("Node with JSPI required")'
scripts/prepare-agentgateway.sh
mkdir -p build/release
stage=$(mktemp -d "$PWD/build/release.XXXXXXXX")
trap 'rm -rf "$stage"' EXIT
name="virland-$target"
prefix="$stage/$name"
runtime="$prefix/lib/virland"
mkdir -p "$prefix/bin" "$runtime"
cc -Wall -Wextra -Werror -O2 host/launcher.c -o "$prefix/bin/virland"
for mode in mcp http; do ln -s virland "$prefix/bin/virland-$mode"; done
node=$(node -p 'process.execPath')
install -m755 "$node" "$prefix/lib/node"
install -m755 build/agentgateway/agentgateway "$prefix/lib/agentgateway"
install -m644 build/agentgateway/LICENSE-agentgateway "$prefix/lib/LICENSE-agentgateway"
nix --extra-experimental-features 'nix-command flakes' build --no-update-lock-file \
    .#clever-wasm.releaseSource -o "$stage/clever"
CLEVER_BIN="$stage/clever/clever" JIT_OUT="$stage/out" CPU_FLAGS="$(cat "$stage/clever/cpu-flags")" \
    CC=clang bash "$stage/clever/tools/build_unkernel.sh"
install -m755 "$stage/out/unkernel_host" "$prefix/lib/virland-clever-wasm"
install -m644 "$stage/clever/LICENSE" "$prefix/lib/LICENSE-clever-wasm"
if [[ "$target" == darwin-arm64 ]]; then
    codesign --force --sign - "$prefix/lib/agentgateway"
    codesign --force --sign - "$prefix/lib/virland-clever-wasm"
fi
license=$(dirname "$node")/../LICENSE
if [[ -f "$license" ]]; then
    cp "$license" "$prefix/lib/LICENSE-node"
else
    curl -fsSL --retry 3 "https://raw.githubusercontent.com/nodejs/node/$(node -v)/LICENSE" -o "$prefix/lib/LICENSE-node"
fi
cp README.md "$prefix/"
mkdir "$prefix/docs"
cp docs/clever-wasm.md docs/unkernel.md "$prefix/docs/"
cp guest/unkernel/computer-use/LICENSE "$prefix/lib/LICENSE-computer-use"
cp guest/unkernel/package{,-lock}.json "$runtime/"
for file in guest/unkernel/*.mjs; do
    [[ "$file" == */test-* ]] || cp "$file" "$runtime/"
done
npm ci --prefix "$runtime" --omit=dev --ignore-scripts --no-audit --no-fund
moonlight=$(python3 guest/unkernel/moonlight/build.py)
cp -R "$moonlight" "$runtime/node_modules/.virland-moonlight"
cp "$(scripts/prepare-desktop.sh)" "$runtime/node_modules/.virland-desktop.mjs"
if [[ "$target" == darwin-arm64 ]]; then
    scripts/start-unkernel.sh --prepare-host
    app="Virland Unkernel.app"
    cp -R "build/unkernel/$app" "$prefix/lib/"
    codesign --force --sign - "$prefix/lib/$app"
fi
COPYFILE_DISABLE=1 tar -czf "$stage/$name.tar.gz" -C "$stage" "$name"
mv "$stage/$name.tar.gz" build/release/
echo "Built build/release/$name.tar.gz"
