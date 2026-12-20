# easy-vm-virtio

Portable **no_std Rust** virtio core plus thin per-OS kernel shims.

The goal is to write the virtio protocol logic (device state machine, feature negotiation,
virtqueue, and the device-specific wire protocols) **once**, and only write a small platform
shim for every target OS (Linux, FreeBSD, NetBSD, OpenBSD, DragonFly, illumos, Solaris,
Windows, macOS DriverKit).

## Layout

- `crates/virtio-core/` — `no_std` Rust library (default feature `std` is only for host tests):
  - `hal.rs` — platform abstraction (`Hal` trait, C ABI `HalTable`)
  - `queue.rs` — split virtqueue (descriptor / avail / used rings)
  - `mmio.rs` — virtio-mmio version 2 transport (QEMU microvm)
  - `pci.rs` — virtio-pci **modern** transport (capability parsing, BAR map, notify)
  - `device.rs` — generic virtio device state machine and feature negotiation
  - `serial.rs` / `serial_dev.rs` — virtio-serial/console protocol + MMIO device driver with C ABI
  - `vsock.rs` — virtio-vsock wire protocol (header, credits, stream state machine)
  - `rpc.rs` — private "extra" host↔guest frame protocol (agent replacement candidate)
- `shims/linux-initramfs/` — Phase-1 Linux shim: static musl `init` + QEMU microvm test.
- `docs/phase1.md` — Phase-1 scope, test instructions, bring-up notes.

## Phase 1 result

- Shared core unit tests: `cargo test` (mock HAL, no VM).
- End-to-end: QEMU `microvm` + `virtio-serial-device` + Linux initramfs shim built against the
  Rust core — control handshake and 5 ping/pong round trips pass.

```sh
cd shims/linux-initramfs && ./run_qemu.sh
```

## Toolchain

The repository pins Rust `1.93.1` via `rust-toolchain.toml`: newer rustc releases ship a
precompiled `core` whose `Formatter::pad_integral` contains VEX-encoded (AVX) instructions,
which fault on the baseline `qemu64` vCPU. The shim and core must also be compiled for baseline
x86-64 (`-march=x86-64 -mno-avx -mno-avx2`) and linked with `--gc-sections`.

## Building the freestanding static library

```sh
cargo build --release --no-default-features --features freestanding
# -> target/release/libvirtio_core.a
```

## License

MIT OR Apache-2.0
