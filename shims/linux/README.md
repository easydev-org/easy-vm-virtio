# Linux kernel module shim (`evcore.ko`)

Loadable PCI driver for the portable Rust virtio core. It implements the C `HalTable` with
Linux primitives (PCI config space via `pci_read_config_*`, BARs via `pci_iomap`,
`dma_alloc_attrs` coherent DMA, `ktime_get_ts64`/`udelay`) and drives the modern virtio-serial
function (`virtio-serial-pci-non-transitional`, 1af4:1043) to serve the EVRP RPC protocol over
the `fileos` port, using kernel VFS calls (filp_open/kernel_read/kernel_write/iterate_dir/
kern_path/start_removing_dentry). On load it releases the in-tree `virtio_pci` binding for
1af4:1043 and registers its own driver.

Processes are spawned with `call_usermodehelper()` from a per-job kthread; stdout/stderr go to
`/tmp/.evcore-N.{out,err}` (the appliance has tmpfs on `/tmp`) and are polled by `proc_poll`.

## Build

Requires the configured/built kernel tree of the same release as the target kernel:

```sh
cd shims/linux
./build-rust.sh                                  # -> virtio_core_kmod.o (nightly + rust-src)
make KDIR=/path/to/linux-7.3.9                   # -> evcore.ko
```

The kernel must export its symbol tables to modules: `CONFIG_MODULES=y` and **not**
`CONFIG_TRIM_UNUSED_KSYMS=y` (the FileOS `linux-appliance.config` disables trims). No
MODVERSIONS / MODULE_SIG / MODULE_COMPRESS is required.

## Load

```sh
insmod /usr/local/bin/evcore.ko
```

On the FileOS Linux appliance `rcS` runs this at boot; the module logs
`evcore 0000:00:05.0: RPC server running on virtio-serial port 1`.
