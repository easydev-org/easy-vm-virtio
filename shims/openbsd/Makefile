# Build the OpenBSD built-in driver shim (evcore.c + virtio_core_kmod.o) into the
# EASYFSMOD_MP kernel. OpenBSD has no loadable kernel module framework, so the shim is
# compiled into the kernel as `evcore* at pci?` (see evcore.conf for the files/config lines).
#
# Run inside an OpenBSD 8.0 builder VM with /usr/src/sys unpacked (sys80.tar.gz) and the
# evcore.c + virtio_core_kmod.o copied to /tmp:
#
#   sh build-in-openbsd.sh
#
# Output: /tmp/evcore-bsd (the new kernel, replace /bsd on the FileOS disk).
