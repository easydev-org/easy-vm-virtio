# Build the FreeBSD kernel shim `evcore.ko`.
#
# Prerequisites:
#   FREEBDS_SRC  FreeBSD 15.2 source tree (e.g. /usr/src)
#   KERNBUILDDIR kernel build directory whose opt_*.h and generated bus_if.h/device_if.h
#                match the kernel the module is loaded into (e.g. /usr/obj/.../sys/EASYFSMOD)
#   BLOB_OBJS    virtio_core_kmod.o, the Rust core linked into one relocatable object
#                (see README.md / build-rust.sh)
#
# Example:
#   bmake -m ${FREEBDS_SRC}/share/mk SRCTOP=${FREEBDS_SRC} SYSDIR=${FREEBDS_SRC}/sys \
#         KERNBUILDDIR=${KERNBUILDDIR} MACHINE=amd64 MACHINE_ARCH=amd64 \
#         BLOB_OBJS=${PWD}/virtio_core_kmod.o \
#         CFLAGS+="-I${KERNBUILDDIR}" all

KMOD=	evcore
SRCS=	evcore.c
SRCS+=	bus_if.h device_if.h pci_if.h
SRCS+=	opt_global.h

CFLAGS+=	-I${.CURDIR}/../common

BLOB_OBJS?=	virtio_core_kmod.o

# virtio-snd registers through sound(4) (sound.ko); evcore.ko depends on it at load time.
.include <bsd.kmod.mk>
