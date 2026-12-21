# Build the NetBSD MISC module shim `evcore.kmod` (virtio core + EVRP RPC over virtio-serial).
#
# Cross-compiled on Linux with the NetBSD EASYFSMOD toolchain (nbmake/nbconfig not needed: the
# shim is a plain MODULE_CLASS_MISC module and includes no ioconf). Adjust N / OBJ paths:
#   N   = NetBSD src+obj tree (e.g. /disks/easyfsmod/kbuild/netbsd)
#   OBJ = EASYFSMOD kernel build directory (for opt_*.h)
#
#   make -f Makefile
#
# Output: evcore.kmod (load in guest with `modload /tmp/evcore.kmod`).
N      ?= /disks/easyfsmod/kbuild/netbsd
TD     := $(N)/netbsd-obj/tooldir.Linux-6.8.0-110-generic-x86_64/bin
S      := $(N)/netbsd-src/usr/src/sys
OBJ    := $(N)/netbsd-obj/sys/arch/amd64/compile/EASYFSMOD
CC     := $(TD)/x86_64--netbsd-gcc
LD     := $(TD)/x86_64--netbsd-ld

CFLAGS := -O2 -std=gnu11 -fno-common -fno-strict-aliasing -ffreestanding \
          -fno-zero-initialized-in-bss -fno-delete-null-pointer-checks \
          -Wno-pointer-sign -Wno-attributes -Wno-type-limits -Wno-sign-compare \
          -Wno-unused-parameter -nostdinc -I. -I../common -I$(OBJ) -I$(S) -I$(S)/arch \
          -I$(S)/../common/include -I$(S)/external/mit/xen-include-public/dist \
          -D_KERNEL -D_MODULE -D_KERNEL_OPT -DAMD64 -DX86_64 \
          -mcmodel=kernel -mno-red-zone -mno-mmx -mno-sse -mno-avx -msoft-float \
          -mindirect-branch=thunk -mindirect-branch-register

all: evcore.kmod

evcore.o: evcore.c
	$(CC) $(CFLAGS) -c evcore.c -o evcore.o

virtio_core_kmod.o:
	./build-rust.sh

evcore.kmod: evcore.o virtio_core_kmod.o
	$(LD) -r -T $(S)/modules/xldscripts/kmodule -d -o evcore.kmod evcore.o virtio_core_kmod.o

clean:
	rm -f evcore.o evcore.kmod
