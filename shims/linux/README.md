# Linux kernel module shim (`evcore.ko`)

Loadable PCI driver for the portable Rust virtio core. It implements the C `HalTable` with
Linux primitives (PCI config space via `pci_read_config_*`, BARs via `pci_iomap`,
`dma_alloc_attrs` coherent DMA, `ktime_get_ts64`/`udelay`) and registers three PCI drivers:

- `evcore` (1af4:1043 modern virtio-serial) serves the EVRP RPC protocol over the `fileos` port,
  using kernel VFS calls (filp_open/kernel_read/kernel_write/iterate_dir/kern_path/
  start_removing_dentry);
- `evcore-blk` (1af4:1042 modern virtio-blk) registers a real `blk-mq` block device
  `/dev/evio-blkN` (`blk_mq_alloc_tag_set` + `blk_mq_alloc_disk` + `add_disk`); `queue_rq` maps
  READ/WRITE/FLUSH requests to `virtio_blk_{read,write,flush}_inst`;
- `evcore-net` (1af4:1041 modern virtio-net) registers a real `net_device` `evio-netN`
  (`alloc_etherdev` + `register_netdev`); `ndo_start_xmit` sends via `virtio_net_tx_inst` and a
  polling kthread drains `virtio_net_rx_inst` into `netif_rx`.

On load it releases any in-tree `virtio_pci` binding for 1af4:1043/1042/1041 with
`device_release_driver()` before registering its own drivers.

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
