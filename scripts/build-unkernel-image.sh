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
overlay="$root/guest/unkernel/computer-use"
revision=bebeebc518461fac4f0fa89186f2c724c02d64dc
mkdir -p "$build"
checkout=$(mktemp -d "$build/computer-use.XXXXXXXX")
cleanup() {
    if [[ -n "$checkout" ]]; then rm -rf -- "$checkout"; fi
}
trap cleanup EXIT

git -C "$checkout" init --quiet
git -C "$checkout" fetch --quiet --depth=1 https://github.com/r33drichards/computer-use.git "$revision"
git -C "$checkout" checkout --quiet --detach FETCH_HEAD
git -C "$checkout" apply --index --unidiff-zero "$overlay/browser.patch"
cp "$overlay"/{flake.nix,flake.lock,module.nix,unkernel-guest.nix,unkernel-image.nix,smoke.py} \
    "$checkout/deploy/instavm-nixos/"
# The nested flake resolves paths relative to the generated checkout.
git -C "$checkout" add deploy/instavm-nixos

if [[ "$target" == source ]]; then
    printf '%s\n' "$checkout/deploy/instavm-nixos"
    checkout=''
    exit
fi

attribute=$target
if [[ "$target" == imageStream && $(uname -s) == Darwin ]]; then
    attribute=packages.aarch64-linux.imageStream
fi
nix --extra-experimental-features 'nix-command flakes' build --no-write-lock-file \
    "$checkout/deploy/instavm-nixos#$attribute" --out-link "$build/$output"
