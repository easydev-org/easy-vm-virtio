# Easy Hypervisor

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
  - `input.rs` / `input_dev.rs` — virtio-input (keyboard/tablet) protocol + driver (config name/ids/evbits, eventq)
  - `gpu.rs` / `gpu_dev.rs` — virtio-gpu 2D (pure software linear framebuffer, no 3D/virgl)
  - `snd.rs` / `snd_dev.rs` — virtio-snd protocol + driver (controlq PCM info/setup/start/stop, txq playback)
  - `evio_channel.rs` / `evio_channel_dev.rs` / `evio_channel_rpc.rs` — private evio-channel device
    (type 42, PCI 1af4:106a): control-plane byte channel (EVRP, evio-ctrl hotplug, display)
  - `evio_shmem.rs` / `evio_shmem_dev.rs` — private evio-shmem device (type 43, PCI 1af4:106b):
    shared-memory data plane (v1 window protocol, doorbell queue)
  - `evio_ctrl.rs` — evio control-plane messages (HELLO/CAPS, VOLUME/PORT hotplug, STATS, snapshot)
  - `rpc.rs` — private "extra" host↔guest frame protocol (EVRP, replaces the userspace agent)

  `virtio-vsock`, `virtio-9p` and `virtio-scsi` were removed from the core (EVRP `FS_*` and
  evio-channel replace them).

- `shims/linux/` — Linux loadable PCI driver `evcore.ko`: EVRP over virtio-serial, plus real
  `blk-mq` block devices (`/dev/evio-blkN`, 1af4:1042) and `net_device` NICs (`evio-netN`, 1af4:1041)
  backed by the shared core
- `shims/freebsd/` — FreeBSD kmod `evcore.ko`: EVRP, real GEOM `g_disk` disks (`/dev/evio-blkN`)
  and `ifnet` Ethernet interfaces (`evio-netN`)
- `shims/netbsd/` — NetBSD MISC kmod `evcore.kmod`: EVRP, real `dk(4)` disks (`/dev/evio-blkNd`)
  and `ifnet` Ethernet interfaces (`evio-net0`)
- `shims/openbsd/` — OpenBSD built-in kernel driver `evcore`: EVRP, real `struct disk`/`bdevsw`
  block devices (`/dev/evio-blkN`) and `ifnet` Ethernet interfaces (`evio-netN`)
- `shims/dragonfly/` — DragonFly kmod `evcore.ko`: EVRP, real `disk_create` block devices
  (`/dev/evio-blkN`) and `ifnet` Ethernet interfaces (`evio-netN`)
- `shims/illumos/` — illumos kernel shim (shared core selftests + EVRP)
- `shims/haiku/` — Haiku kernel add-on shim (legacy driver + shared core selftests + EVRP)
- `shims/darwin/` — Darwin/PureDarwin IOKit kext shim (shared core selftests + EVRP)
- `shims/windows/` — Windows x64 WDM driver shim `evcore.sys` (also ReactOS x64; x86_64 only; selftests + EVRP)
- `shims/redox/` — Redox userspace driver shim (`evcore`, Rust binary linking the shared core; selftests + EVRP)
- Every OS shim serves the same EVRP protocol over evio-channel (or the virtio-serial `fileos` port as
  fallback) — files, exec/job/kill, shutdown — so the driver can replace a userspace guest agent;
  see `docs/shims.md`.
- `shims/linux-initramfs/` — Phase-1 Linux shim: static musl `init` + QEMU microvm/q35 tests
  (`qemu_test.py` for the raw port, `rpc_test.py` for the private RPC protocol; `PCI=1` selects
  the virtio-pci modern transport on q35).
- `docs/phase1.md` — Phase-1 scope, test instructions, bring-up notes.

## EVRP implementation and device coverage

EVRP is **our own application protocol** (`rpc.rs` / `rpc_server.rs`: `"EVRP"` header + kind/seq/len +
payload). It is not part of the virtio specification and is independent of the hypervisor's cloud
desktop protocol. The primary transport is **EVRP over evio-channel** (`evio_channel_rpc.rs`,
private device 1af4:106a); the standard virtio-serial device (1af4:1043, `virtserialport` named
`fileos`) remains as console / fallback carrier (`serial_rpc.rs`). The RPC server is
transport-neutral, so either carrier reuses the same protocol and server with a small adapter.

Current EVRP operations are the control plane: `PING/INFO/AUTH`, `FS_READ/FS_WRITE/FS_STAT/FS_LIST/
FS_DELETE`, `EXEC/JOB/EXEC_STATUS/KILL`, `SHUTDOWN`. Large file transfer uses `FS_READ`/`FS_WRITE`
with offset and chunking (the host sends the path, no shared disk or host-side filesystem parser is
needed). Throughput is bounded by the serial carrier (currently small buffers, single in-flight TX,
and polling sleeps); see `docs/shims.md` for tuning notes.

### Goal: an OS with all native virtio drivers removed stays fully interactive

The target is that an OS with our `evcore` driver installed (and every native virtio driver
removed) can still do **everything the VM needs**:

- **Storage**: virtio-blk (root/data disks) — required on every OS.
- **Network**: virtio-net (NIC) — required on every OS.
- **EVRP**: virtio-serial port for file access, exec/job/kill, shutdown, and any control-plane
  RPC — required on every OS.
- **Input**: virtio-input keyboard/tablet/mouse registered into the OS input subsystem — required
  for a usable desktop/console.
- **Display**: virtio-gpu (2D framebuffer / mode set / scanout) registered into the OS display
  stack — required for graphical output.
- **Audio**: virtio-snd (PCM playback and, where available, capture) registered into the OS audio
  stack — required for sound.
- **Randomness**: virtio-rng registered as the OS entropy source — required when no other
  hardware RNG is present.
- **Memory balloon**: virtio-balloon managed by our driver (own physical pages + PFN inflate/
  deflate + config polling) — required for host memory reclaim; no OS balloon framework needed.

Not required for the "fully interactive without native virtio" goal (and no longer in the core):

- **virtio-scsi / virtio-9p / virtio-vsock**: removed from `virtio-core`; host file access goes
  through EVRP `FS_*`, bulk/control traffic goes through evio-channel / evio-shmem.
- **VGA/xHCI/PS2/IDE/SATA**: not virtio; the firmware/OS can use them for boot or fallback, but
  they are not part of our virtio driver set.

So of the 11 virtio device types, the **required per-OS set is 8**: blk, net, serial (console /
fallback), input, gpu, snd, rng, balloon — plus the two private evio devices (evio-channel for
EVRP/control, evio-shmem for bulk data). scsi, 9p and vsock were removed from the core. See
`docs/shims.md` for the current 10-OS verification matrix.

### How to implement the remaining devices

1. **Core side**: `virtio-core` already has PCI/MMIO drivers and C ABIs for the 8 standard
   devices (including input `virtio_input_*`, gpu `virtio_gpu_*`, snd `virtio_snd_*`, rng and
   balloon) and the two private evio devices. What remains is mostly:
   - multi-instance / stream-style APIs where the OS needs concurrent access (e.g. snd PCM
     playback with periodic buffers, gpu dirty-rect/scanout, input event delivery);
   - interrupt or event-driven wakeups (currently polling) for low latency and low idle CPU;
   - per-device DMA buffers large enough for real workloads (gpu framebuffer, snd period buffers,
     serial TX/RX, blk queues).
2. **Per-OS shim**: register each device into the OS-native subsystem instead of only running
   self-tests:
   - input: Linux evdev/input_dev, BSD wscons/evdev, illumos VUID/kbtrans, Haiku input_server,
     Darwin IOHID, Windows HID/kbdclass, Redox inputd;
   - gpu: Linux DRM/KMS or fbdev, BSD wsdisplay/fb, illumos fb, Haiku accelerant/app_server,
     Darwin IOFramebuffer, Windows display driver (hardest), Redox DRM;
   - snd: Linux ALSA, BSD pcm/audio, illumos audio DDI, Haiku media kit, Darwin IOAudio/CoreAudio,
     Windows PortCls/KS, Redox audiod;
   - rng: OS random source or a char device;
   - balloon: driver-owned physical pages + PFN inflate/deflate + a thread polling config
     `num_pages`, deflating on shutdown/unload.
3. **EVRP extension for input/display/audio**: if the host must inject input or receive video/
   audio through EVRP rather than through the emulated devices, extend EVRP with media/input frame
   kinds and a capability handshake. This is separate from the OS registration above and can reuse
   the transport-neutral `RpcServer`. evio-channel / evio-shmem are the intended carriers for
   control and bulk media; virtio-serial remains the fallback.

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
