# Build the DragonFly BSD driver module `evcore.ko` (virtio core + EVRP RPC over virtio-serial).
#
# Run inside the DragonFly 6.4 builder VM after unpacking the DragonFly source into /usr/src
# and building the EASYFSMOD64 kernel into /usr/obj/usr/src/sys/EASYFSMOD64 (see
# easy-vm-filemod/fileos/builder/dragonfly-kernel.py). Copy evcore.c + virtio_core_kmod.o
# into a work dir and run:
#
#   make KERNBUILDDIR=/usr/obj/usr/src/sys/EASYFSMOD64 WERROR=
#
# Output: evcore.ko (load with `kldload /tmp/evcore.ko`).
KMOD= evcore
SRCS= evcore.c
SRCS+= bus_if.h device_if.h pci_if.h
SRCS+= channel_if.h mixer_if.h
SRCS+= virtio_core_kmod.o
.include <bsd.kmod.mk>
