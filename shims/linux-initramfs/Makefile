# Build the Phase-1 Linux initramfs shim (static musl binary linking libvirtio_core.a).
#
# Requires: musl-gcc, cpio, gzip, cargo.
# Output: init (static binary) and initrd.cpio.gz.

CORE_DIR := ../../crates/virtio-core
CORE_LIB := ../../target/release/libvirtio_core.a

.PHONY: all core init initrd rpc-test clean

all: initrd

core:
	cd ../.. && cargo build --release --no-default-features --features freestanding

init: init.c $(CORE_LIB)
	musl-gcc -static -O2 -Wall -march=x86-64 -mno-avx512f -I../common -o init init.c $(CORE_LIB)

initrd: init
	echo init | cpio -o -H newc 2>/dev/null | gzip -9 > initrd.cpio.gz

rpc-test: initrd
	KERNEL=$${KERNEL:-/tmp/virtio_test/linux-microvm-bzImage} INITRD=$$PWD/initrd.cpio.gz \
		SOCK=/tmp/virtio_test/serial.sock CONSOLE=/tmp/virtio_test/console.log \
		python3 -u rpc_test.py

clean:
	rm -f init initrd.cpio.gz
