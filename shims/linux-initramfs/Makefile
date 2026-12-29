# Build the Phase-1 Linux initramfs shim (static musl binary linking libvirtio_core.a).
#
# Requires: musl-gcc, cpio, gzip, cargo, static busybox (BUSYBOX, default /bin/busybox).
# Output: init (static binary) and initrd.cpio.gz.

CORE_DIR := ../../crates/virtio-core
CORE_LIB := ../../target/release/libvirtio_core.a

.PHONY: all core init initrd rpc-test clean

all: initrd

core:
	cd ../.. && cargo build --release --no-default-features --features freestanding

init: init.c $(CORE_LIB)
	musl-gcc -static -O2 -Wall -march=x86-64 -mno-avx512f -I../common -o init init.c $(CORE_LIB)

# Static busybox provides /bin/sh and the applets used by EVRP EXEC/JOB tests (evrp_test.py).
BUSYBOX ?= /bin/busybox

initrd: init
	rm -rf initrd-root
	mkdir -p initrd-root/bin initrd-root/tmp
	cp init initrd-root/init
	cp $(BUSYBOX) initrd-root/bin/busybox
	for app in sh sleep ls cat echo pwd mkdir rm test env; do ln -sf busybox initrd-root/bin/$$app; done
	( cd initrd-root && find . | cpio -o -H newc 2>/dev/null | gzip -9 ) > initrd.cpio.gz
	rm -rf initrd-root

rpc-test: initrd
	KERNEL=$${KERNEL:-/tmp/virtio_test/linux-microvm-bzImage} INITRD=$$PWD/initrd.cpio.gz \
		SOCK=/tmp/virtio_test/serial.sock CONSOLE=/tmp/virtio_test/console.log \
		python3 -u rpc_test.py

clean:
	rm -f init initrd.cpio.gz
	rm -rf initrd-root
