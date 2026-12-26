# Windows EvBlk StorPort miniport (`evblk.sys`, x86_64)

A StorPort SCSI miniport for the virtio-blk modern PCI function (`1af4:1042`,
revision 1), driving the shared Rust virtio-blk core (`virtio_blk_*` C ABI in
`crates/virtio-core`) through `evblk_hw.c`.

- `evblk_hw.c` / `evblk_hw.h`: StorPort HAL glue - 256-byte PCI config snapshot
  (`StorPortGetBusData`/`StorPortSetBusDataByOffset`), BAR probe + `MmMapIoSpace`
  (MmNonCached), contiguous DMA below 4 GiB, `KeQueryPerformanceCounter`.
- `evblk.c`: miniport entry points (`HwFindAdapter` matches 1af4:1042,
  `HwInitialize` allocates a virtio-blk instance and binds BAR0/BAR1, `HwStartIo`
  translates SCSI CDBs: TEST UNIT READY, INQUIRY, READ CAPACITY(10),
  SERVICE ACTION IN(16) READ CAPACITY(16), MODE SENSE(6/10), REQUEST SENSE,
  READ(10/16), WRITE(10/16), SYNCHRONIZE CACHE(10/16), START STOP UNIT).
  `evblk_hw_*` chunks requests at 32 KiB (the core buffer size); capacity and
  logical block size come from the virtio config space.
- `evblk.inf`: StorPort INF matching `PCI\VEN_1AF4&DEV_1042` (boot-start service
  `evblk` in the SCSI Miniport load order group).

## Build

Same toolchain as `../evgpu`: clang-cl + GNU ld (`x86_64-w64-mingw32-ld`),
WDK 10.0.26100 headers (`/work/wdk/inc`), WDK `storport.lib` symbols turned
into a clean import library (`libstorport.a` via `dlltool`; the MSVC archive also
carries CRT objects with relocations GNU ld cannot place), mingw-w64
`libntoskrnl.a`/`libhal.a`, and `../virtio_core_x86_64.a`.

```sh
EVSIGN_CERT=/work/val-win/leaf2.cert.pem EVSIGN_KEY=/work/val-win/leaf2.key ./build.sh
```

The post-link step strips the COFF symbol table and packs raw sections like
`../evgpu/build.sh` so Windows CodeIntegrity hashes the same bytes as Authenticode.

## Status

Skeleton compiled and signed (`evblk.sys`, PE32+ native, imports `storport.sys`,
`ntoskrnl.exe`, `HAL.dll`). Not yet installed/booted in `val-win48`; the catalog
(`evblk.cat`) still has to be generated in the guest with `New-FileCatalog` and
signed with the same test leaf, and `pnputil /add-driver evblk.inf /install`
verified. Hotplug/multi-volume (VOLUME_ADD/REMOVE via `evio_ctrl`) is a later phase.
