# Build the Linux kernel module shim `evcore.ko` (virtio core + EVRP RPC over virtio-serial).
#
# Usage (against a configured/built kernel tree of the SAME release as the target kernel):
#   make KDIR=/path/to/linux-7.3.9
#
# Output: evcore.ko (load in guest with `insmod evcore.ko`).
KDIR ?= /lib/modules/$(shell uname -r)/build

obj-m := evcore.o
evcore-y := evcore_main.o virtio_core_kmod.o
ccflags-y += -I$(src)/../common -Wno-unused-function -Wno-unused-variable

all:
	$(MAKE) -C $(KDIR) M=$(PWD) modules

clean:
	$(MAKE) -C $(KDIR) M=$(PWD) clean
