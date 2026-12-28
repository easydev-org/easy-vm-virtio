#!/usr/bin/env bash
# Build the FreeBSD kernel module `evcore.ko` (evio-channel EVRP + virtio drivers)
# on Linux without the FreeBSD build system.
#
# Requirements:
#   - FreeBSD 15.2 source tree at FREEBDS_SRC (default /work/freebsd-src/usr/src)
#   - generated if headers in KBUILD (default /work/freebsd-obj/kbuild):
#     bus_if.h device_if.h pci_if.h vnode_if*.h opt_*.h offset.inc, machine/x86 symlinks
#   - Rust core object from build-rust.sh: shims/freebsd/virtio_core_kmod.o
#
# Kernel C rules (no FPU/SSE in kernel, kernel code model) are mandatory: without
# -mno-sse FreeBSD panics with "Unregistered use of FPU in kernel" during attach,
# and without -mcmodel=kernel the linker emits R_X86_64_32 relocs that
# link_elf_obj rejects ("unexpected relocation type 10").
set -euo pipefail
cd "$(dirname "$0")"

SRC="${FREEBDS_SRC:-/work/freebsd-src/usr/src}"
KB="${KBUILD:-/work/freebsd-obj/kbuild}"
CORE="${CORE_OBJ:-$PWD/virtio_core_kmod.o}"
OUT="${OUT:-/work/freebsd-obj/evcore.ko}"
OBJ="${OUT%.ko}.o"

clang -target x86_64-unknown-freebsd15.2 -D_KERNEL -DVIMAGE=1 -nostdinc \
  -mcmodel=kernel -mno-red-zone -fno-stack-protector -fno-pic -fno-common -O2 -w \
  -mno-mmx -mno-sse -mno-sse2 -mno-sse3 -mno-ssse3 -mno-sse4.1 -mno-sse4.2 \
  -mno-avx -mno-avx2 -msoft-float \
  -isystem "$(clang -print-resource-dir)/include" \
  -I"$KB" -I"$SRC/sys" -I"$SRC/sys/amd64/include" -I"$SRC/sys/x86/include" \
  -I"$SRC/sys/dev/pci" -I"$SRC/sys/dev/virtio" -I"$SRC/sys/contrib/ck/include" \
  -I"$PWD/../common" -I"$PWD" \
  -c evcore.c -o "$OBJ"

ld.lld -m elf_x86_64_fbsd --build-id=sha1 -r -o "$OUT" "$OBJ" "$CORE"

# link_elf_obj rejects R_X86_64_32 (type 10); assert there are none.
if readelf -r "$OUT" | grep -q 'R_X86_64_32 '; then
  echo "ERROR: $OUT contains R_X86_64_32 relocations (use -mcmodel=kernel)" >&2
  exit 1
fi
echo "built $OUT"
