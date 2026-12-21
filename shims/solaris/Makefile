# Build the Solaris 11.4 driver shim `evcore` (ELF kmod).
#
# Run inside an illumos/OmniOS build environment (gcc 14 + Solaris ld):
#   make evcore
#
# Output: evcore (relocatable kmod object), then run patch-reloc.py to rewrite the
# R_AMD64_PLT32 relocations emitted by the linker into R_AMD64_PC32 (Solaris 11.4 krtld
# rejects PLT32, while illumos accepts both).
#
# The C compiler flags MUST match the kernel ABI: kernel code model, no red zone, and
# -mno-mmx -mno-sse -mno-sse2 -msoft-float (otherwise GCC emits XMM instructions which fault
# in the kernel because the kernel stack is not 16-byte aligned and SSE is disabled).
KMOD := evcore
CC ?= /opt/gcc-14/bin/gcc
LD ?= /usr/bin/ld
CFLAGS := -I../common -mcmodel=kernel -mno-red-zone -mno-mmx -mno-sse -mno-sse2 -msoft-float \
          -fno-asynchronous-unwind-tables -fno-pic -fno-stack-protector -fno-builtin \
          -D_KERNEL -O2 -Wall

all: evcore

evcore: evcore.o virtio_core_kmod.o
	$(LD) -ztype=kmod -o $@ evcore.o virtio_core_kmod.o
	python3 patch-reloc.py $@ $@.patched && mv $@.patched $@

evcore.o: evcore.c
	$(CC) $(CFLAGS) -c evcore.c -o $@

virtio_core_kmod.o:
	./build-rust.sh

clean:
	rm -f evcore evcore.o evcore.patched
