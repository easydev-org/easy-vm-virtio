# Redox OS userspace driver shim (`evcore`)

Redox drivers are user-space processes. `evcore` implements the `HalTable` primitives with the
Redox kernel schemes and legacy PCI config I/O, then drives every present virtio PCI function
(modern non-transitional `1af4:1040+type`) with the shared Rust core and runs the same self-tests
as the kernel shims: blk/rng/balloon/net/serial/input/p9/scsi/gpu(2D)/snd/vsock.

- PCI config: 0xCF8/0xCFC port I/O after `SYS_IOPL` (root).
- BAR mapping: `/scheme/memory/physical@uc` + `mmap(MAP_SHARED)` (BARs > 1 MiB are skipped so the
  large virtio-gpu framebuffer BAR is not mapped by the generic PCI scanner).
- DMA: `/scheme/memory/zeroed@wb?phys_contiguous` + `mmap(MAP_PRIVATE)` + `SYS_VIRTTOPHYS` (949).
- Scheme service: `redox-scheme` 0.12 `Socket::create()` + `INIT_NOTIFY` registration
  (`type = { scheme = "evcore" }` in a `.service` unit); exposes `/scheme/evcore/{report,run,status,evrp}`.
- GPU: `ev_gpu_selftest` uses `virtio_gpu_framebuffer_init_noscanout()` (64x32 linear B8G8R8A8,
  2D only) so Redox's own display driver keeps the scanout.
- Build (needs the Redox relibc static sysroot `redoxlibs/` from the guest image):

```sh
REDOXLIBS=/path/to/redoxlibs ./build.sh     # -> ./evcore
```

Run as root inside Redox: `evcore` (all devices), `evcore selftest <dev>`, or as a scheme unit.
Self-tests verified on the latest Redox server image: `BLK/RNG/BALLOON/NET/SERIAL/INPUT/P9/SCSI/GPU/SND/VSOCK_TEST PASS`.
