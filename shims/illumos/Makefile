# Build the illumos driver shims `evcore` (block/EVRP) and `evnet` (GLD net) (ELF kmod,
# `ld -ztype=kmod`).
#
# Run inside an illumos/OmniOS build environment (the OmniOS r151060 builder VM has gcc 14):
#   make -f Makefile CC=/opt/gcc-14/bin/gcc LD=/usr/bin/ld
#
# The C compiler flags MUST match the illumos kernel ABI: kernel code model, no red zone, and
# -mno-mmx -mno-sse -msoft-float (otherwise GCC emits XMM instructions, which fault in the
# kernel because the kernel stack is not 16-byte aligned and SSE is disabled in CR0/CR4).
KMOD := evcore
NETMOD := evnet
CC ?= /opt/gcc-14/bin/gcc
LD ?= /usr/bin/ld
CFLAGS := -I../common -mcmodel=kernel -mno-red-zone -mno-mmx -mno-sse -mno-sse2 -msoft-float \
          -fno-asynchronous-unwind-tables -fno-pic -fno-stack-protector -fno-builtin \
          -D_KERNEL -O2 -Wall

all: $(KMOD) $(NETMOD)

$(KMOD): evcore.o virtio_core_kmod.o
	$(LD) -ztype=kmod -o $@ evcore.o virtio_core_kmod.o

$(NETMOD): evnet.o virtio_core_kmod.o
	$(LD) -ztype=kmod -N misc/gld -N misc/mac -N drv/ip -o $@ evnet.o virtio_core_kmod.o

evcore.o: evcore.c
	$(CC) $(CFLAGS) -c evcore.c -o $@

evnet.o: evnet.c
	$(CC) $(CFLAGS) -c evnet.c -o $@

virtio_core_kmod.o:
	./build-rust.sh

clean:
	rm -f $(KMOD) $(NETMOD) evcore.o evnet.o
