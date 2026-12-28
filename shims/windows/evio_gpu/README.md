# Windows evio-gpu display driver (`evio-gpu.sys`, x86_64)

A WDDM **display-only miniport** (KMDOD) for the virtio-gpu modern PCI function
(`1af4:1050`, revision 1), the Windows counterpart of macOS `evio-gpu`
(`IOFramebuffer`).  It is derived from Microsoft's KMDOD sample
(`video/KMDOD` in `microsoft/Windows-driver-samples`, MS-PL) and drives the
device through the shared Rust virtio-gpu 2D core (`virtio_gpu_*` C ABI in
`crates/virtio-core`) via `evio-gpu_hw.c`.

- `evio-gpu_hw.c` / `evio-gpu_hw.h`: DXGKRNL_INTERFACE glue (PCI config space via
  `DxgkCbReadDeviceSpace`, BAR mapping via `DxgkCbMapMemory`, contiguous DMA,
  `HalTable` for the Rust core).  Unlike the KMDOD sample it does not use
  `DxgkCbAcquirePostDisplayOwnership`; it initialises virtio-gpu itself,
  binds scanout 0 to its own 2D resource and reports that DMA framebuffer as
  the scanout `PhysicAddress` (`virtio_gpu_framebuffer_phys()`).
- `bdd.cxx` / `bdd_dmm.cxx` / `bdd_ddi.cxx` / `bdd_util.cxx` / `blthw.cxx`:
  the KMDOD miniport, extended with the evio-gpu mode list
  (640x480 .. 3840x2160), a resize hook in `CommitVidPn`
  (`evio-gpu_hw_resize` -> `virtio_gpu_resize`) and per-present dirty-rect
  flushes (`evio-gpu_hw_flush_rects` -> `virtio_gpu_flush_rect`).
- `evio-gpu.inf`: Display-class INF matching
  `PCI\VEN_1AF4&DEV_1050&SUBSYS_11001AF4&REV_01`.

## Build (no Visual Studio / WDK installer)

Requires LLVM `clang-cl`, GNU ld (`x86_64-w64-mingw32-ld` + its
`libntoskrnl.a`/`libhal.a`), `llvm-ar`/`llvm-objcopy`, plus the public NuGet
packages `Microsoft.Windows.WDK.x64` and `Microsoft.Windows.SDK.CPP` (headers
merged into a flat include dir) — see `build.sh`.

```sh
EVSIGN_CERT=leaf.cert.pem EVSIGN_KEY=leaf.key EVSIGN_CA=ca.pem ./build.sh   # -> evio-gpu.sys
```

Use GNU ld, not `lld-link`: every lld-link variant of this driver fails to
start with error 487 (0x1E7, invalid address).  GNU ld also leaves a COFF
symbol table and points the empty `.bss` section at the next section's file
offset; `build.sh` strips the symbol table, zeroes `.bss` PointerToRawData and
packs the raw sections contiguously so that Windows CodeIntegrity computes the
same image hash as Authenticode (otherwise the device fails with 0x34 /
0xc0000428, "file hash could not be found").

The leaf signing certificate must be CA:FALSE with the Code Signing EKU and be
issued by a CA present in the guest's `Root` store; add the leaf certificate
to `TrustedPublisher` as well.  The INF must ship with a catalog
(`evio-gpu.cat`, e.g. generated in the guest with
`New-FileCatalog -Path C:\evio-gpu -CatalogFilePath C:\evio-gpu\evio-gpu.cat -CatalogVersion 2.0`
and signed with the same leaf).

Install inside the guest (test signing on): add the test CA to `Root` and
`TrustedPublisher`, then `pnputil /add-driver evio-gpu.inf /install` (or
`devcon`/Device Manager "Update driver").  The display class driver binds the
virtio-gpu function and Windows switches the desktop onto the evio-gpu scanout.

## Related shim change

`evcore.c` implements EVRP `SET_DISPLAY` (`w_set_display`): when no evio-gpu
miniport owns the GPU it initialises virtio-gpu on demand, resizes the scanout
and keeps it alive for the host to read (useful for headless evio-only
guests); when evio-gpu is bound, Windows' own display stack drives the scanout.
