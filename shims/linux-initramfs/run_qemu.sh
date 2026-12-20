#!/usr/bin/env bash
# Run the Phase-1 QEMU microvm end-to-end test locally.
#
# Usage: ./run_qemu.sh [path-to-linux-microvm-bzImage]
# Env:
#   KERNEL  kernel bzImage (default: /tmp/virtio_test/linux-microvm-bzImage)
#   SKIP_FETCH=1  do not try to download the kernel from the kernels-v1 release
set -euo pipefail
cd "$(dirname "$0")"

KERNEL="${1:-${KERNEL:-/tmp/virtio_test/linux-microvm-bzImage}}"
if [ ! -f "$KERNEL" ] && [ "${SKIP_FETCH:-0}" != "1" ]; then
    mkdir -p "$(dirname "$KERNEL")"
    gh release download kernels-v1 -R easydev-org/easy-vm-filemod \
        -p 'linux-microvm-bzImage' -D "$(dirname "$KERNEL")" --clobber
fi
test -f "$KERNEL" || { echo "kernel not found: $KERNEL" >&2; exit 1; }

make core initrd
mkdir -p /tmp/virtio_test
KERNEL="$KERNEL" INITRD="$PWD/initrd.cpio.gz" \
    SOCK="/tmp/virtio_test/serial.sock" CONSOLE="/tmp/virtio_test/console.log" \
    python3 -u qemu_test.py
