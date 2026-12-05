#!/usr/bin/env bash
# Boot a UTM Linux VM on the patched QEMU with virland's devices attached.
#
#   scripts/start-vm.sh /path/to/Linux.utm [extra qemu args...]
#
# See qemu/run-vm.sh for details and settings. Quit the VM in UTM first.
exec "$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)/qemu/run-vm.sh" "$@"
