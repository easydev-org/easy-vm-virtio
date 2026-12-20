# Phase 1 — portable virtio core + Linux QEMU microvm test

## Scope

Phase 1 delivers the OS-independent virtio core and proves it end-to-end on a real
QEMU `microvm` guest running Linux.

### Shared core (`crates/virtio-core`)

| Module | Contents |
|---|---|
| `hal` | `Hal` trait (MMIO, DMA, PCI config, time, logging) + C ABI `HalTable` / `HalTableAdapter` |
| `queue` | split virtqueue: descriptor/avail/used rings, free-list, `EVENT_IDX` avail_event |
| `mmio` | virtio-mmio **version 2** transport: probe, feature negotiation, queue setup, notify, ISR ack |
| `pci` | virtio-pci **modern** transport: capability parsing, BAR map, common config, queue setup, notify |
| `device` | transport-agnostic device state machine / feature negotiation |
| `serial` | virtio-serial/console wire protocol: control messages, queue indices, feature bits |
| `serial_dev` | full virtio-serial device driver over virtio-mmio with a C ABI (`virtio_serial_*`) |
| `vsock` | virtio-vsock wire protocol: 44-byte header, packet/op types, credit accounting, stream state machine |
| `rpc` | private "extra" host↔guest frame protocol (agent replacement candidate) |

### Device protocols in Phase 1

1. **virtio-serial / virtio-console (device id 3)** — implemented end-to-end (control queue
   handshake + named port byte stream) and verified in QEMU.
2. **virtio-vsock (device id 19)** — protocol layer (header, credits, stream state machine) done
   and unit-tested; device driver is Phase 2. The host side needs `/dev/vhost-vsock`, which is not
   available in the current container, while virtio-serial only needs a QEMU chardev.

### Explicitly out of scope for Phase 1

virtio-blk, net, fs/9p, gpu, input, balloon, mem, pmem, iommu, scsi, sound, rng.

## Linux shim (`shims/linux-initramfs`)

A static musl `init` that links `libvirtio_core.a` and implements the C `HalTable`:

- MMIO via `/dev/mem` (QEMU microvm virtio-mmio slots at `0xfeb00000 + i*0x200`);
- DMA via anonymous `MAP_LOCKED` pages + `/proc/self/pagemap` physical addresses;
- time via `clock_gettime`;
- a line protocol over the named port: `GUEST_READY`, `ping:<payload>` → `pong:<payload>`, `quit`.

The kernel boots with `initcall_blacklist=virtio_mmio_init` so the built-in Linux
virtio-mmio driver does not claim the slot; the Rust core drives the device instead.

## Running the test

```sh
cd shims/linux-initramfs
./run_qemu.sh
```

The script downloads `linux-microvm-bzImage` from the `kernels-v1` release (unless cached),
builds the core + initramfs, starts QEMU microvm with
`-device virtio-serial-device -chardev socket,... -device virtserialport,chardev=...,name=fileos`,
and checks 5 ping/pong round trips. The vCPU is `Skylake-Client-v4` by default (override with
`CPU=...`).

## Private RPC over virtio-serial

`shims/linux-initramfs/init.c` also runs the private RPC server (`rpc=1` on the kernel command
line): the Rust core dispatches EVRP frames to the shim's file operations (`read_file`,
`write_file`, `stat_file`, `list_dir`). The host-side test is `shims/linux-initramfs/rpc_test.py`:

```sh
cd shims/linux-initramfs && make rpc-test
```

It exercises PING, INFO, FS_STAT, FS_READ, FS_WRITE, read-back, FS_LIST, error status and
SHUTDOWN over the virtio-serial port. This is the "driver replaces the userspace agent" path:
file operations are served without any agent daemon.

## virtio-pci modern transport test

The same shim also supports a virtio-pci modern function (`pci=1` on the kernel command line,
`virtio_serial_init_pci` in the core). The QEMU test runs with `-machine q35` +
`virtio-serial-pci-non-transitional`:

```sh
cd shims/linux-initramfs
PCI=1 python3 -u qemu_test.py
PCI=1 python3 -u rpc_test.py
```

The shim reads the PCI vendor/device IDs and BAR addresses from `/sys/bus/pci/devices/*/config`
and implements the PCI config-space HAL callbacks via `pread`/`pwrite` on that file. The core
parses the virtio vendor capabilities (common / notify / ISR / device) and drives the common
configuration structure over the mapped BAR.

## Host-side unit tests

```sh
cargo test
```

Covers split queue alloc/publish/pop, MMIO probe/init/queue setup with a mock HAL, serial control
messages and queue indices, vsock header/credits/state machine, RPC frame roundtrip, and the
device state machine.

## Toolchain pin

## Notes / gotchas found during bring-up

- virtio-serial queue indices are: 0/1 = port0 rx/tx, 2/3 = control rx/tx, 4/5 = port1 rx/tx.
- The driver must send `DEVICE_READY` on the control transmitq after `DRIVER_OK`; QEMU then sends
  `DEVICE_ADD` for each port, the driver replies `PORT_READY`, and QEMU sends `PORT_NAME` and
  `PORT_OPEN`.
- QEMU only forwards host data to a port after the guest sends `PORT_OPEN(value=1)`.
- Control receive buffers must be replenished **before** processing a control message: QEMU emits
  the next control message synchronously while handling the previous one.
- Buffers published before `DRIVER_OK` are not consumed; notify again after setting `DRIVER_OK`.
- MMIO register accesses must be 32-bit for registers (including `Status` and `QueueNum`).
- The QEMU test uses `-cpu Skylake-Client-v4` (AVX2 class, like the project's Intel profile), not
  `qemu64`: rustc's precompiled `core` may contain VEX-encoded (AVX/AVX2) instructions, which fault
  on the baseline `qemu64` vCPU. Override with `CPU=...`.
