# Haiku kernel driver shim (`evcore`)

A Haiku kernel add-on (legacy BeOS-style driver: `api_version`,
`init_hardware`/`init_driver`/`uninit_driver`, `publish_devices`,
`find_device` + `device_hooks`) implementing the shared C `HalTable` with
Haiku kernel primitives and driving every virtio PCI function through
`crates/virtio-core`:

- PCI enumeration / config space: `bus_managers/pci/v1` module
  (`get_nth_pci_info`, `read_pci_config`, `write_pci_config`)
- BAR MMIO: `map_physical_memory(..., B_ANY_KERNEL_ADDRESS, ...)`
- DMA: `create_area(..., B_CONTIGUOUS, ...)` + `get_memory_map()` for the
  physical address
- time: `system_time()` / `snooze()`

At `init_driver()` it scans `1af4:1040..107f`, initialises each device with
`virtio_{blk,rng,balloon,net,serial,input,p9,scsi,gpu,snd,vsock}_init_pci` from
the shared Rust core, runs the shared self-tests and writes the report to
`sReport`. The report is both logged with `dprintf()` and exposed as the
character device `/dev/evcore` (`cat /dev/evcore`; writing ioctl `0x1000` reruns
the tests).

When a virtio-serial function with an opened named port is found, `evcore` also
starts the shared EVRP RPC server on it (`virtio_rpc_init` + a kernel thread
calling `virtio_serial_poll`/`virtio_rpc_poll`), so the host can drive the
guest's filesystem/exec/power directly over the virtio-serial port with no
userspace agent (`evrp_test.py`).

`evcore` is installed at `/boot/system/add-ons/kernel/drivers/bin/evcore` with a
symlink in `add-ons/kernel/drivers/dev/evcore` so the devfs driver scanner loads
it on boot.

## Build

No Haiku toolchain is needed: `clang -target x86_64-unknown-haiku` compiles the
C shim and `ld.lld` links it against a `KERNEL_BASE`-versioned symbol stub of
`kernel.so` (the same way Haiku's own add-ons link). The Rust core is built
with `-C relocation-model=pic` for a `x86_64-unknown-none-elf` target spec and
merged into one object with `ld.lld -r`.

```sh
HAIKU_HEADERS=/path/to/haiku/headers ./build.sh   # -> ./evcore
```

## Test

`evcore_test.py` boots the Haiku scratch disk (with `evcore` installed) under
QEMU/KVM with virtio-blk/rng/balloon/net/serial devices attached and runs
`cat /dev/evcore` through the agent:

```
BLK_TEST PASS
RNG_TEST PASS
BALLOON_TEST PASS
NET_TEST PASS
SERIAL_TEST PASS
```
