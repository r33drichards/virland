#!/usr/bin/env bash
set -euo pipefail
root=$(cd "$(dirname "$0")/.." && pwd -P)
runtime="$root/guest/unkernel"
build="$root/build/unkernel"
node=$(command -v node)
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
printf '%s\n' "$desktop"
