# Redox OS userspace driver shim (`evcore`)

Redox drivers are user-space processes. `evcore` implements the `HalTable` primitives with the
Redox kernel schemes and legacy PCI config I/O, then drives every present virtio PCI function
(modern non-transitional `1af4:1040+type`) with the shared Rust core and runs the same self-tests
as the kernel shims (blk/rng/balloon/net/serial).

- PCI config: 0xCF8/0xCFC port I/O after `SYS_IOPL` (root).
- BAR mapping: `/scheme/memory/physical@uc` + `mmap(MAP_SHARED)`.
- DMA: `/scheme/memory/zeroed@wb?phys_contiguous` + `mmap(MAP_PRIVATE)` + `SYS_VIRTTOPHYS` (949).
- Build (needs the Redox relibc static sysroot `redoxlibs/` from `redox-support.tar.zst`):

```sh
REDOXLIBS=/path/to/redoxlibs ./build.sh     # -> ./evcore
```

Run as root inside Redox: `evcore` (all devices) or `evcore blk|rng|balloon|net|serial`.
