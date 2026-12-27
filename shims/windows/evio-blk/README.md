# Windows evio-blk StorPort miniport (`evio-blk.sys`, x86_64)

A StorPort SCSI miniport for the virtio-blk modern PCI function (`1af4:1042`,
revision 1), driving the shared Rust virtio-blk core (`virtio_blk_*` C ABI in
`crates/virtio-core`) through `evio-blk_hw.c`.

- `evio-blk_hw.c` / `evio-blk_hw.h`: StorPort HAL glue - 256-byte PCI config snapshot
  (`StorPortGetBusData`/`StorPortSetBusDataByOffset`), BAR probe + `MmMapIoSpace`
  (MmNonCached), contiguous DMA below 4 GiB, `KeQueryPerformanceCounter`.
- `evio-blk.c`: miniport entry points (`HwFindAdapter` matches 1af4:1042,
  `HwInitialize` allocates a virtio-blk instance and binds BAR0/BAR1, `HwStartIo`
  translates SCSI CDBs: TEST UNIT READY, INQUIRY, READ CAPACITY(10),
  SERVICE ACTION IN(16) READ CAPACITY(16), MODE SENSE(6/10), REQUEST SENSE,
  READ(10/16), WRITE(10/16), SYNCHRONIZE CACHE(10/16), START STOP UNIT).
  `evio-blk_hw_*` chunks requests at 32 KiB (the core buffer size); capacity and
  logical block size come from the virtio config space.
- `evio-blk.inf`: StorPort INF matching `PCI\VEN_1AF4&DEV_1042` (boot-start service
  `evio-blk` in the SCSI Miniport load order group).

## Build

Same toolchain as `../evio-gpu`: clang-cl + GNU ld (`x86_64-w64-mingw32-ld`),
WDK 10.0.26100 headers (`/work/wdk/inc`), WDK `storport.lib` symbols turned
into a clean import library (`libstorport.a` via `dlltool`; the MSVC archive also
carries CRT objects with relocations GNU ld cannot place), mingw-w64
`libntoskrnl.a`/`libhal.a`, and `../virtio_core_x86_64.a`.

```sh
EVSIGN_CERT=/work/val-win/leaf2.cert.pem EVSIGN_KEY=/work/val-win/leaf2.key ./build.sh
```

The post-link step strips the COFF symbol table and packs raw sections like
`../evio-gpu/build.sh` so Windows CodeIntegrity hashes the same bytes as Authenticode.

## Verified (Windows 11 VM val-win55, 2026-12-26)

- `evio-blk.cat` generated in-guest with `New-FileCatalog -CatalogVersion 2.0`,
  signed with the leaf2/CA test cert; `pnputil /add-driver C:\evio-blk\evio-blk.inf /install`
  returned 3010 (reboot required).
- After reboot the virtio-blk boot controller (PCI\VEN_1AF4&DEV_1042&SUBSYS_11001AF4&REV_01)
  is bound as **"Easy Hypervisor evio-blk SCSI Adapter"** (Driver Name `oem8.inf`, Status
  Started), the `evio-blk` service is registered (Start 0 = boot, Group SCSI Miniport,
  Owners oem8.inf) and Windows boots from the evio-blk-attached disk (`C:\` online,
  ~112 GiB free). The previous `viostor` package (oem4.inf) was replaced for this device.
- Note: `evio-blk.inf` needs the exact `SUBSYS_11001AF4&REV_01` entry and a DriverVer
  newer than viostor's for `pnputil /add-driver /install` to take over the device.
- Not yet verified: read/write data integrity through the miniport (INQUIRY/READ CAPACITY
  worked well enough for the volume to come online), multi-queue, and hotplug
  (VOLUME_ADD/REMOVE via `evio_ctrl`, later phase).
