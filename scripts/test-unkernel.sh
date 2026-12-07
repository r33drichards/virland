#!/usr/bin/env bash
set -euo pipefail

cli=$(command -v "${1:-virland}")
[[ "$cli" == /* ]] || cli="$PWD/$cli"
test_root=$(mktemp -d /private/tmp/virland-wasm-test.XXXXXX)
source_state="$test_root/source"
recovery_state="$test_root/recovery"
disk_file=nixos-computer-use-data.img
export VIRLAND_STATE_DIR
VIRLAND_STATE_DIR=$source_state

cleanup() {
    status=$?
    trap - EXIT
    for VIRLAND_STATE_DIR in "$source_state" "$recovery_state"; do
        for name in wasm-test wasm-restored legacy-recovered; do
            if [[ -f "$VIRLAND_STATE_DIR/instances/$name/config.json" ]]; then
                "$cli" stop "$name" >/dev/null || status=1
            fi
        done
    done
    if (( status == 0 )); then
        rm -r -- "$test_root"
    else
        printf 'Smoke-test state and guest logs are in %s\n' "$test_root" >&2
    fi
    exit "$status"
}
trap cleanup EXIT

expect_failure() {
    local message=$1
    shift
    if "$cli" "$@" > "$test_root/failure.log" 2>&1; then
        printf 'Virland unexpectedly succeeded with %s\n' "$*" >&2
        exit 1
    fi
    grep -F "$message" "$test_root/failure.log"
}

"$cli" create wasm-test --headless --cpus 2 --memory-mib 2048
"$cli" start wasm-test
"$cli" exec wasm-test -- /bin/sh -c 'printf "saved\n" > "$HOME/wasm-marker" && sync' </dev/null
"$cli" stop wasm-test
"$cli" snapshot wasm-test baseline

printf '%s\n' '{"formatVersion":2}' > "$source_state/instances/wasm-test/data-disk.json"
expect_failure 'Data disk format 2 is incompatible' start wasm-test

VIRLAND_STATE_DIR=$recovery_state
snapshots="$recovery_state/snapshots/wasm-test"
portable="$snapshots/baseline"
mkdir -p "$snapshots"
mv "$source_state/snapshots/wasm-test/baseline" "$portable"
disk_size=$(stat -f %z "$portable/$disk_file")
jq -e --argjson size "$disk_size" '
    .version == 2 and .config.wasmImage == "computer-use.wasm" and
    .dataDisk.size == $size and .dataDisk.formatVersion == 1 and
    (.dataDisk.sha256 | test("^[0-9a-f]{64}$"))
' "$portable/snapshot.json" >/dev/null

damaged="$snapshots/damaged"
mkdir "$damaged"
ln "$portable/computer-use.wasm" "$damaged/computer-use.wasm"
cp "$portable/snapshot.json" "$damaged/snapshot.json"
cp -c "$portable/$disk_file" "$damaged/$disk_file"
printf 'X' | dd of="$damaged/$disk_file" bs=1 count=1 conv=notrunc 2>/dev/null
expect_failure 'Data disk SHA-256 mismatch' restore wasm-test damaged --as wasm-restored
dd if=/dev/null of="$damaged/$disk_file" bs=1 seek=2048 2>/dev/null
expect_failure 'Data disk size mismatch' restore wasm-test damaged --as wasm-restored
jq '.dataDisk.formatVersion = 2' "$portable/snapshot.json" > "$damaged/snapshot.json"
expect_failure 'Data disk format 2 is incompatible' restore wasm-test damaged --as wasm-restored
[[ ! -e "$recovery_state/instances/wasm-restored" ]]

"$cli" restore wasm-test baseline --as wasm-restored
bundle="$test_root/transported-backup"
mv "$portable" "$bundle"
"$cli" start wasm-restored
[[ $(cat "$recovery_state/instances/wasm-restored/boot-image") == "$recovery_state/instances/wasm-restored/computer-use.wasm" ]]
marker=$("$cli" exec wasm-restored -- /bin/sh -c 'cat "$HOME/wasm-marker"' </dev/null)
[[ "$marker" == saved ]]
[[ $("$cli" exec wasm-restored -- uname -m </dev/null) == aarch64 ]]

mcp=$("$cli" inspect wasm-restored | jq -er .mcp)
check_mcp() {
    for attempt in {1..30}; do
        if curl -fsS --max-time 5 "$mcp" \
            -H 'Content-Type: application/json' -H 'Accept: application/json, text/event-stream' \
            --data '{"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":"2025-03-26","capabilities":{},"clientInfo":{"name":"virland-smoke","version":"1"}}}' \
            > "$test_root/mcp-response" 2> "$test_root/mcp-error" &&
            grep -F 'protocolVersion' "$test_root/mcp-response" >/dev/null; then
            return 0
        fi
        sleep 1
    done
    printf 'The restored guest did not answer MCP initialization on %s\n' "$mcp" >&2
    return 1
}
check_mcp
"$cli" stop wasm-restored

legacy="$snapshots/legacy"
mkdir "$legacy"
cp -c "$bundle/$disk_file" "$legacy/$disk_file"
jq '.version = 1 | del(.dataDisk, .config.wasmImage) | .config.baseImage = "/missing/computer-use.ext4"' \
    "$bundle/snapshot.json" > "$legacy/snapshot.json"
expect_failure 'Restore a version 1 snapshot with --wasm-image PATH' restore wasm-test legacy --as legacy-recovered
(cd "$bundle" && "$cli" restore wasm-test legacy --as legacy-recovered --wasm-image ./computer-use.wasm)
"$cli" start legacy-recovered
[[ $("$cli" exec legacy-recovered -- cat wasm-marker </dev/null) == saved ]]
"$cli" delete legacy-recovered
"$cli" list --archives --json | jq -e '
    length == 1 and (.[0].name | startswith("legacy-recovered-")) and .[0].allocatedBytes > 0
' >/dev/null
printf 'Verified Wasm boot, portable restore, legacy migration, disk integrity, archive reporting, and MCP forwarding\n'
