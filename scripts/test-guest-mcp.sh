#!/usr/bin/env bash
set -euo pipefail
root=$(cd "$(dirname "$0")/.." && pwd -P)
cli="${VIRLAND_CLI:-$root/scripts/virland}"
state=$(mktemp -d)
export VIRLAND_STATE_DIR="$state"
cleanup() {
    if (( $? != 0 )); then tail -n 100 "$state/instances/smoke/guest.log" >&2 || true; fi
    "$cli" stop smoke >/dev/null 2>&1 || true
    rm -rf "$state"
}
trap cleanup EXIT
options=(--headless --wasm-image "${1:?Pass a Virland Wasm guest image}")
if [[ -n ${VIRLAND_TEST_RUNTIME:-} ]]; then options+=(--runtime "$VIRLAND_TEST_RUNTIME"); fi
"$cli" create smoke "${options[@]}"
"$cli" start smoke
url=$("$cli" inspect smoke | jq -er .mcp)
# The MCP gateway may still be starting when the guest shell becomes ready.
for attempt in 1 2 3 4; do
    if python3 "$root/guest/unkernel/computer-use/smoke.py" --url "$url" --mcp-only &&
        python3 "$root/guest/unkernel/computer-use/smoke.py" --url "${url%/mcp}/direct/mcp" --direct --mcp-only; then
        exit 0
    fi
    if (( attempt < 4 )); then sleep 3; fi
done
exit 1
