#!/usr/bin/env bash
set -euo pipefail

if [[ $# -gt 1 ]]; then
    printf 'Usage: %s [unkernelImage|imageStream|source]\n' "$0" >&2
    exit 2
fi
target=${1:-unkernelImage}
case "$target" in
    unkernelImage) output=computer-use-image ;;
    imageStream) output=computer-use-docker ;;
    source) ;;
    *) printf 'Unknown build target: %s\n' "$target" >&2; exit 2 ;;
esac

root=$(cd "$(dirname "$0")/.." && pwd -P)
build="$root/build/unkernel"

if [[ "$target" == source ]]; then
    printf '%s\n' "$root"
    exit
fi
mkdir -p "$build"

attribute=$target
if [[ "$target" == imageStream && $(uname -s) == Darwin ]]; then
    attribute=packages.aarch64-linux.imageStream
fi
nix --extra-experimental-features 'nix-command flakes' build --no-write-lock-file \
    "$root#$attribute" --out-link "$build/$output"
