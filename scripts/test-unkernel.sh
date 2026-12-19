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
if [[ -n ${VIRLAND_TEST_RUNTIME:-} ]]; then options+=(--runtime "$VIRLAND_TEST_RUNTIME"); fi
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

for ((attempt = 1; attempt <= 4; attempt++)); do
    if initialize; then break; fi
    if (( attempt == 4 )); then
        printf 'The restored guest did not answer MCP initialization on %s\n' "$mcp" >&2
        exit 1
    fi
    sleep 1
done

windows() { "$cli" windows wasm-restored --json; }
terminal_ids() {
    windows | jq -cer '[.[] | select(.appId == "foot" and .attached == false) | .id] | sort |
        select(length == 2 and (.[0] | startswith("c")) and (.[1] | startswith("h")))'
}
terminal_pids() { "$cli" exec wasm-restored -- ps -C foot -o pid= </dev/null; }

# The default terminal uses the primary display. Keep a second client
# blocked in read on the separate display until we type into it after wake.
"$cli" open wasm-restored --headless -- foot /bin/sh -c '
    read -r title && printf "\033]0;%s\007" "$title"
    sleep 60
'
for ((n = 0; n < 60; n++)); do
    if ids=$(terminal_ids); then break; fi
    sleep 0.5
done
if [[ -z "$ids" ]]; then
    echo "Missing test terminals" >&2
    windows >&2
    exit 1
fi
pids=$(terminal_pids)

"$cli" hibernate wasm-restored
[[ $("$cli" inspect wasm-restored | jq -r .state) == sleeping ]]
initialize
# Check before any command that could launch a replacement app.
if [[ $(terminal_ids) != "$ids" || $(terminal_pids) != "$pids" ]]; then
    echo "Expected the original terminals $ids after wake" >&2
    windows >&2
    exit 1
fi
[[ $("$cli" exec wasm-restored -- cat /proc/sys/kernel/random/boot_id </dev/null) == "$boot" ]]

# Exercise input and a fresh window update through the restored link.
detached=$(jq -r '.[1]' <<<"$ids")
jq -nc --arg id "$detached" '{windowId:$id, operations:[{type:"keyboard.type",params:{text:"resumed\n"}}]}' |
    "$cli" exec wasm-restored -- /usr/bin/kwbox vsock connect 1025 2 |
    jq -e '.results[0].success' >/dev/null
for ((n = 0; n < 20; n++)); do
    if windows | jq -e --arg id "$detached" 'any(.[]; .id == $id and .title == "resumed")' >/dev/null; then
        printf 'Verified Wasm boot, disk restore, persistent files, hibernation, MCP wake and Wayland continuity\n'
        exit 0
    fi
    sleep 0.25
done
echo "Restored terminal did not respond to input" >&2
windows >&2
exit 1
