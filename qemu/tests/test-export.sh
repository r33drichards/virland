#!/bin/bash
# End-to-end test of the IOSurface export against a VM booted with
#   scripts/start-vm.sh (export socket: /tmp/virland/export.sock, or EXPORT_SOCK)
#
#   SSH="ssh -p 2222 user@127.0.0.1" qemu/tests/test-export.sh [png_dir]
#
# SSH must reach the guest non-interactively, with passwordless sudo there
# (the test opens /dev/dri/renderD128).
set -uo pipefail
HERE="$(cd "$(dirname "$0")/.." && pwd)"
: "${SSH:?set SSH to the command that reaches the guest}"
EXPORT_SOCK="${EXPORT_SOCK:-/tmp/virland/export.sock}"
CLIENT="$HERE/build/out/vgx-client"
PNG_DIR="${1:-}"
fail=0

$SSH 'mkdir -p ~/vgx && cat > ~/vgx/vgx-guest.c' < "$HERE/tests/vgx-guest.c"
$SSH 'cd ~/vgx && gcc -O2 -Wall vgx-guest.c -o vgx-guest -lEGL -lGLESv2 -l:libgbm.so.1' || exit 1

# start vgx-guest with ARGS in the background, print its first resource id
start_guest() {
    $SSH "cd ~/vgx; sudo -n pkill -x vgx-guest; sleep 0.3; (sudo -n ./vgx-guest $1 > out.txt 2> err.txt < /dev/null &); sleep 2; cat err.txt >&2; cat out.txt" |
        awk '/^RES/{print $2; exit}'
}

check() { # name, client args...
    local name=$1; shift
    echo "== $name"
    if ! "$CLIENT" "$EXPORT_SOCK" "$@"; then
        echo "FAIL: $name"; fail=1
    fi
}

png() { [ -n "$PNG_DIR" ] && echo "-o $PNG_DIR/$1.png"; }

res=$(start_guest "")
check "default buffer (RT|SAMPLER|SHARED), res $res" $res -n 200 $(png default)
res=$(start_guest "-s")
check "scanout buffer (native MTLTexture), res $res" $res -n 200 $(png scanout)
for wh in 1920x1080 2880x1800 3456x2234; do
    res=$(start_guest "-w ${wh%x*} -h ${wh#*x}")
    check "$wh, res $res" $res -n 200
done

echo "== animated: every frame exported must carry its own frame marker"
$SSH 'sudo -n pkill -x vgx-guest'
while read -r tag res w h f; do
    m=$("$CLIENT" "$EXPORT_SOCK" "$res" | awk '/marker/{print $NF}')
    if [ "$m" = "$f" ]; then echo "  frame $f res $res: fresh"; else echo "  frame $f res $res: STALE (marker $m)"; fail=1; fi
done < <($SSH 'cd ~/vgx; sudo -n timeout 12 ./vgx-guest -n 12 -i 500 2>/dev/null')

$SSH 'sudo -n pkill -x vgx-guest'
[ $fail = 0 ] && echo "ALL PASSED" || echo "SOME TESTS FAILED"
exit $fail
