# Build the Phase-1 Linux initramfs shim (static musl binary linking libvirtio_core.a).
#
# Requires: musl-gcc, cpio, gzip, cargo.
# Output: init (static binary) and initrd.cpio.gz.

CORE_DIR := ../../crates/virtio-core
CORE_LIB := ../../target/release/libvirtio_core.a

.PHONY: all core init initrd clean

all: initrd

core:
	cd ../.. && RUSTFLAGS="-C target-cpu=x86-64 -C target-feature=-avx,-avx2,-sse4.2" cargo build --release --no-default-features --features freestanding

init: init.c $(CORE_LIB)
	musl-gcc -static -O2 -Wall -march=x86-64 -mno-avx -mno-avx2 -mno-sse4.2 \
		-ffunction-sections -fdata-sections -Wl,--gc-sections -o init init.c $(CORE_LIB)

initrd: init
	echo init | cpio -o -H newc 2>/dev/null | gzip -9 > initrd.cpio.gz

clean:
	rm -f init initrd.cpio.gz
