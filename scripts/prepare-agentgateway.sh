#!/usr/bin/env bash
# Build the same fork revision as the Nix package. Nothing is downloaded when
# an MCP client starts Virland.
set -euo pipefail
root=$(cd "$(dirname "$0")/.." && pwd -P)
build="$root/build/agentgateway"
src="$build/src"
rev=$(node -p 'JSON.parse(require("node:fs").readFileSync(0)).nodes.agentgateway.locked.rev' < "$root/flake.lock")
[[ "$rev" =~ ^[0-9a-f]{40}$ ]] || { echo 'Invalid Agentgateway revision' >&2; exit 1; }
if [[ ! -d "$src/.git" ]]; then
    git init --quiet "$src"
fi
cd "$src"
if [[ $(git rev-parse --verify HEAD 2>/dev/null || true) != "$rev" ]]; then
    git fetch --depth=1 https://github.com/r33drichards/agentgateway.git "$rev"
    git checkout --quiet --detach "$rev"
fi
if [[ -n $(git status --porcelain) ]]; then
    echo "Local changes in $src prevent a pinned Agentgateway build" >&2
    exit 1
fi
export CARGO_TARGET_DIR="$src/target"
export CARGO_PROFILE_QUICK_RELEASE_OPT_LEVEL=1 CARGO_PROFILE_QUICK_RELEASE_INCREMENTAL=false
export CARGO_PROFILE_QUICK_RELEASE_STRIP=symbols
cargo build --locked --profile quick-release -p agentgateway-app
install -m755 "$CARGO_TARGET_DIR/quick-release/agentgateway" "$build/agentgateway"
install -m644 LICENSE "$build/LICENSE-agentgateway"
