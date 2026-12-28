# Windows evio-balloon PnP driver (`evio-balloon.sys`, x86_64)

A WDM function driver for the virtio-balloon modern PCI function
(`1af4:1045`, `0x1040 + VIRTIO_ID_BALLOON=5`, revision 1) and transitional
`1af4:1002`, driving the shared Rust virtio-balloon core (`virtio_balloon_*`
C ABI in `crates/virtio-core`).

- `evio_balloon.c`: `DriverEntry` registers the PnP driver and creates the
  control device `\Device\EvioBalloon` (`\DosDevices\EvioBalloon`). `AddDevice`
  attaches an FDO to the PCI PDO; `IRP_MN_START_DEVICE` maps BAR0 (modern
  0x4000) / BAR1 (MSI-X 0x2000) and calls `virtio_balloon_init_pci`. IOCTLs:
  - `0x00222000` query: `{ready, num_pages, actual, config_actual, feats_lo, feats_hi}`
  - `0x00222004` inflate: in `{pages}` -> out `{rc, actual}` (allocates
    contiguous 4 KiB pages below 4 GiB and submits their PFNs)
  - `0x00222008` deflate: in `{pages}` -> out `{rc, actual}`
- `evio-balloon.inf`: `Class=System` PnP INF matching `PCI\VEN_1AF4&DEV_1045`.
- A diagnostic report is written to `C:\evio-balloon-report.txt` on start.

## Build

Same toolchain as `../evio-net` (clang-cl + GNU ld + WDK 10.0.26100 headers,
mingw-w64 `libntoskrnl.a`/`libhal.a`, `../virtio_core_x86_64.a`).

```sh
./build.sh
```

## Verified (Windows 11 VM val-win-balloon, 2026-12-27)

- Host q35 exposes `[virtio.balloon] enabled = true` at `0:9.0`
  (device 1af4:1045) with the host-side PCI virtio-balloon device added in
  easy-hypervisor (`VirtioBalloonMmio` implements `VirtioDevice`, `[virtio.balloon]`
  config, `request_inflate`/`request_free_page_hint`/`balloon_actual` forwarding).
- `evio-balloon.cat` generated in-guest and signed with the leaf2/CA test cert;
  `pnputil /add-driver C:\evio-balloon\evio-balloon.inf /install` binds the device as
  **"Easy Hypervisor evio-balloon Memory Balloon"** (Class System, Status OK,
  Problem `CM_PROB_NONE`).
- `\\.\EvioBalloon` test: `query` ready=1; `inflate 4` -> rc=4 actual=4;
  `deflate 2` -> rc=2 actual=2; second query shows `actual=2 config_actual=2`.
