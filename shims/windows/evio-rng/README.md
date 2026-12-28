# Windows evio-rng PnP driver (`evio-rng.sys`, x86_64)

A WDM function driver for the virtio-rng modern PCI function (`1af4:1044`,
`0x1040 + VIRTIO_ID_RNG=4`, revision 1) and the transitional `1af4:1005`,
driving the shared Rust virtio-rng core (`virtio_rng_*` C ABI in
`crates/virtio-core`).

- `evio_rng.c`: `DriverEntry` registers the PnP driver and creates the control
  device `\Device\EvioRng` (`\DosDevices\EvioRng`). `AddDevice` attaches an FDO
  to the PCI PDO; `IRP_MN_START_DEVICE` maps BAR0 (modern 0x4000) / BAR1
  (MSI-X 0x2000) and calls `virtio_rng_init_pci`. `IRP_MJ_READ` fills the
  caller buffer with `virtio_rng_read()` (serialized by a fast mutex);
  `IOCTL 0x00222000` returns `{ready, reads, bytes, features_lo}`.
- `evio-rng.inf`: `Class=System` PnP INF matching `PCI\VEN_1AF4&DEV_1044`
  (and `1005`).
- A diagnostic report is written to `C:\evio-rng-report.txt` on start.

## Build

Same toolchain as `../evio-net` (clang-cl + GNU ld + WDK 10.0.26100 headers,
mingw-w64 `libntoskrnl.a`/`libhal.a`, `../virtio_core_x86_64.a`).

```sh
./build.sh
```

## Verified (Windows 11 VM val-win-rng, 2026-12-27)

- Host q35 exposes `[virtio.rng] enabled = true` at `0:9.0` (device 1af4:1044).
- `evio-rng.cat` generated in-guest (`New-FileCatalog -CatalogVersion 2.0`) and
  signed with the leaf2/CA test cert; `pnputil /add-driver C:\evio-rng\evio-rng.inf /install`
  binds the device as **"Easy Hypervisor evio-rng Random Number Generator"**
  (Class System, Status Started, Problem `CM_PROB_NONE`).
- `C:\evio-rng-report.txt`: `START_DEVICE bus=0 slot=9 init_rc=0 hw_start=0`.
- `\\.\EvioRng` read test: two 32-byte reads both returned 32 bytes, non-zero
  and different (`f158f60f...` vs `9584d4e3...`).
