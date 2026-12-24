# easy-vm-virtio

Portable **no_std Rust** virtio core plus thin per-OS kernel shims.

The goal is to write the virtio protocol logic (device state machine, feature negotiation,
virtqueue, and the device-specific wire protocols) **once**, and only write a small platform
shim for every target OS (Linux, FreeBSD, NetBSD, OpenBSD, DragonFly, illumos, Redox,
Haiku, Darwin, Windows x64 / ReactOS x64).  (Hurd is not a target.)

## Layout

- `crates/virtio-core/` — `no_std` Rust library (default feature `std` is only for host tests):
  - `hal.rs` — platform abstraction (`Hal` trait, C ABI `HalTable`)
  - `dma_pool.rs` — unified DMA buffer pool shared by every OS shim (64 KiB chunks from the platform allocator, coalescing free list, released on detach)
  - `queue.rs` — split virtqueue (descriptor / avail / used rings)
  - `mmio.rs` — virtio-mmio version 2 transport (QEMU microvm)
  - `pci.rs` — virtio-pci **modern** transport (capability parsing, BAR map, notify)
  - `device.rs` — generic virtio device state machine and feature negotiation
  - `serial.rs` / `serial_dev.rs` — virtio-serial/console protocol + MMIO device driver with C ABI
  - `blk.rs` / `blk_dev.rs` — virtio-blk protocol + PCI/MMIO device driver with C ABI
  - `rng.rs` / `rng_dev.rs` — virtio-rng protocol + PCI/MMIO device driver with C ABI
  - `balloon.rs` / `balloon_dev.rs` — virtio-balloon protocol + PCI/MMIO device driver with C ABI
  - `net.rs` / `net_dev.rs` — virtio-net protocol + PCI/MMIO device driver with C ABI
  - `serial_rpc.rs` / `rpc_server.rs` — in-kernel EVRP RPC server (files + jobs)
  - `vsock.rs` / `vsock_dev.rs` — virtio-vsock wire protocol + PCI/MMIO driver (stream connect/send/recv)
  - `input.rs` / `input_dev.rs` — virtio-input (keyboard/tablet) protocol + driver (config name/ids/evbits, eventq)
  - `p9.rs` / `p9_dev.rs` — 9P2000.L protocol + virtio-9p driver (version/attach/walk/lopen/read/write/getattr/readdir/statfs)
  - `scsi.rs` / `scsi_dev.rs` — virtio-scsi protocol + driver (INQUIRY/READ CAPACITY/READ10/WRITE10/SYNC CACHE)
  - `gpu.rs` / `gpu_dev.rs` — virtio-gpu 2D (pure software linear framebuffer, no 3D/virgl)
  - `snd.rs` / `snd_dev.rs` — virtio-snd protocol + driver (controlq PCM info/setup/start/stop, txq playback)
  - `rpc.rs` — private "extra" host↔guest frame protocol (EVRP, replaces the userspace agent)
- `shims/linux/` — Linux loadable PCI driver `evcore.ko`: EVRP over virtio-serial, plus real
  `blk-mq` block devices (`/dev/evblkN`, 1af4:1042) and `net_device` NICs (`evnetN`, 1af4:1041)
  backed by the shared core
- `shims/freebsd/` — FreeBSD kmod `evcore.ko`: EVRP, real GEOM `g_disk` disks (`/dev/evblkN`)
  and `ifnet` Ethernet interfaces (`evnetN`)
- `shims/netbsd/` — NetBSD MISC kmod `evcore.kmod`: EVRP, real `dk(4)` disks (`/dev/evblkNd`)
  and `ifnet` Ethernet interfaces (`evnet0`)
- `shims/openbsd/` — OpenBSD built-in kernel driver `evcore`: EVRP, real `struct disk`/`bdevsw`
  block devices (`/dev/evblkN`) and `ifnet` Ethernet interfaces (`evnetN`)
- `shims/dragonfly/` — DragonFly kmod `evcore.ko`: EVRP, real `disk_create` block devices
  (`/dev/evblkN`) and `ifnet` Ethernet interfaces (`evnetN`)
- `shims/illumos/` — illumos kernel shim (shared core selftests + EVRP)
- `shims/haiku/` — Haiku kernel add-on shim (legacy driver + shared core selftests + EVRP)
- `shims/darwin/` — Darwin/PureDarwin IOKit kext shim (shared core selftests + EVRP)
- `shims/windows/` — Windows x64 WDM driver shim `evcore.sys` (also ReactOS x64; x86_64 only; selftests + EVRP)
- `shims/redox/` — Redox userspace driver shim (`evcore`, Rust binary linking the shared core; selftests + EVRP)
- Every OS shim serves the same EVRP protocol over the virtio-serial `fileos` port (files, exec/job/kill, shutdown),
  so the driver can replace a userspace guest agent; see `docs/shims.md`.
- `shims/linux-initramfs/` — Phase-1 Linux shim: static musl `init` + QEMU microvm/q35 tests
  (`qemu_test.py` for the raw port, `rpc_test.py` for the private RPC protocol; `PCI=1` selects
  the virtio-pci modern transport on q35).
- `docs/phase1.md` — Phase-1 scope, test instructions, bring-up notes.

## Phase 1 result

- Shared core unit tests: `cargo test` (mock HAL, no VM).
- End-to-end: QEMU `microvm` (`-cpu Skylake-Client-v4`) + `virtio-serial-device` + Linux initramfs
  shim built against the Rust core — control handshake and 5 ping/pong round trips pass.
- Private RPC (`rpc.rs` / `rpc_server.rs` / `serial_rpc.rs`): PING, INFO, FS_READ, FS_WRITE,
  FS_STAT, FS_LIST, SHUTDOWN over the virtio-serial port, no userspace agent daemon.
- virtio-pci modern transport (`pci.rs`): the same serial + RPC tests pass on QEMU `q35` with
  `virtio-serial-pci-non-transitional` (capability parsing, BAR mapping, common config, notify).

```sh
cd shims/linux-initramfs && ./run_qemu.sh
```

## Toolchain

## Building the freestanding static library

```sh
cargo build --release --no-default-features --features freestanding
# -> target/release/libvirtio_core.a
```

## License

MIT OR Apache-2.0
