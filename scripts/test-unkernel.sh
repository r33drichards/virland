#!/usr/bin/env bash
set -euo pipefail

cli=${1:-virland}
export VIRLAND_STATE_DIR
VIRLAND_STATE_DIR=$(mktemp -d "${TMPDIR:-/tmp}/virland-wasm-test.XXXXXX")

cleanup() {
    status=$?
    trap - EXIT
    for name in wasm-test wasm-restored; do
        if [[ -f "$VIRLAND_STATE_DIR/instances/$name/config.json" ]]; then
            "$cli" stop "$name" >/dev/null || status=1
        fi
    done
    if (( status == 0 )); then
        rm -rf -- "$VIRLAND_STATE_DIR"
    else
        printf 'Smoke-test state and guest logs are in %s\n' "$VIRLAND_STATE_DIR" >&2
    fi
    exit "$status"
}
trap cleanup EXIT

options=(--headless --cpus 2 --memory-mib 2048)
if [[ -n ${2:-} ]]; then options+=(--wasm-image "$2"); fi
"$cli" create wasm-test "${options[@]}"
"$cli" start wasm-test
"$cli" exec wasm-test -- /bin/sh -c 'printf "saved\n" > "$HOME/wasm-marker" && sync' </dev/null
"$cli" stop wasm-test
"$cli" snapshot wasm-test baseline

legacy="$VIRLAND_STATE_DIR/snapshots/wasm-test/legacy"
mkdir "$legacy"
printf '%s\n' '{"version":1,"config":{"baseImage":"computer-use.ext4"}}' > "$legacy/snapshot.json"
if "$cli" restore wasm-test legacy --as wasm-restored > "$VIRLAND_STATE_DIR/legacy.log" 2>&1; then
    printf 'The legacy snapshot unexpectedly restored\n' >&2
    exit 1
fi
grep -F 'requires the version 2 Wasm format' "$VIRLAND_STATE_DIR/legacy.log" >/dev/null

image=$("$cli" snapshots wasm-test --json | jq -er '
    select(length == 1 and .[0].version == 2) | .[0].config.wasmImage | select(endswith(".wasm"))
')
"$cli" restore wasm-test baseline --as wasm-restored
"$cli" start wasm-restored
[[ $(cat "$VIRLAND_STATE_DIR/instances/wasm-restored/boot-image") == "$image" ]]
marker=$("$cli" exec wasm-restored -- /bin/sh -c 'cat "$HOME/wasm-marker"' </dev/null)
[[ "$marker" == saved ]]
[[ $("$cli" exec wasm-restored -- uname -m </dev/null) == aarch64 ]]

mcp=$("$cli" inspect wasm-restored | jq -er .mcp)
boot=$("$cli" exec wasm-restored -- cat /proc/sys/kernel/random/boot_id </dev/null)
[[ -n "$boot" ]]
initialize() {
    curl -fsS --max-time 60 "$mcp" \
        -H 'Content-Type: application/json' -H 'Accept: application/json, text/event-stream' \
        --data '{"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":"2025-03-26","capabilities":{},"clientInfo":{"name":"virland-smoke","version":"1"}}}' \
        > "$VIRLAND_STATE_DIR/mcp-response" 2> "$VIRLAND_STATE_DIR/mcp-error" &&
        grep -F 'protocolVersion' "$VIRLAND_STATE_DIR/mcp-response" >/dev/null
}
for attempt in {1..4}; do
    if initialize; then
        "$cli" hibernate wasm-restored
        [[ $("$cli" inspect wasm-restored | jq -r .state) == sleeping ]]
        initialize
        [[ $("$cli" exec wasm-restored -- cat /proc/sys/kernel/random/boot_id </dev/null) == "$boot" ]]
        printf 'Verified Wasm boot, disk restore, persistent files, hibernation and MCP wake\n'
        exit 0
    fi
    sleep 1
done
printf 'The restored guest did not answer MCP initialization on %s\n' "$mcp" >&2
exit 1
