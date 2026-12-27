# Darwin / PureDarwin IOKit kext shim (`evcore.kext`)

PureDarwin has no DriverKit runtime (no `.dext`, no `SystemExtensions.framework`,
and `DriverKit.framework` ships headers only with non-Apple-ABI iig-lite msgids),
so the Darwin shim is an IOKit kernel extension (`org.easydev.driver.evcore`)
bound to `IOPCIDevice` via `IOPCIPrimaryMatch` (`1af4:1040..107f`).

`Evcore` implements the shared C `HalTable` with IOKit primitives:

- PCI config space: `IOPCIDevice::configRead8/16/32` + `configWrite8/16/32`
- BAR MMIO: `getDeviceMemoryWithRegister(reg)->map(kIOMapAnywhere)` with a
  BAR-size probe and `IOMemoryDescriptor::withPhysicalAddress()` fallback
- DMA: `IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task,
  kIODirectionInOut | kIOMemoryPhysicallyContiguous, ...)` + `getPhysicalAddress()`
- time: `clock_get_uptime()` / `IODelay()`

On `start()` it runs the shared Rust core self-tests for the device type
(virtio-blk / rng / balloon / net / serial), logs the results through `IOLog()`
and mirrors the report to COM1 (`EVCORE_REPORT_BEGIN` .. `EVCORE_REPORT_END`)
so a headless QEMU run can read it from the serial log.  The blk self-test
writes sector 8 and is therefore only run on a scratch disk of at most 16 MiB;
larger virtio-blk devices (an OpenCore ESP, a macOS system disk) report
`BLK_TEST SKIP` instead of being written.

The personality uses `IOMatchCategory` `evcore` so it can co-exist with
`AppleVirtIO` (which claims the same `1af4:1040..107f` functions), and the
`IOPCIPrimaryMatch` list covers the modern device IDs only (`0x1040..0x107f`).
Transitional devices (`0x1000..0x1003`) are left to the system's own drivers.

## Build

No Xcode toolchain is needed: `clang++ -target x86_64-apple-darwin -fapple-kext`
compiles the C++ shim and `ld64.lld` links an `MH_BUNDLE`.  The Rust core is
built with a custom `x86_64-apple-macosx` target spec (`darwin-kernel.json`) via
`-Z build-std`.

`ld64.lld` does not emit real kext binaries: it produces `MH_BUNDLE` with dyld
bind opcodes in `LC_DYLD_INFO_ONLY`, lazy stubs (`__stubs`, `__stub_helper`,
`__la_symbol_ptr`), `LC_BUILD_VERSION`, `LC_FUNCTION_STARTS`, `LC_DATA_IN_CODE`
and an `LC_LOAD_DYLIB`.  `kmutil` and OpenCore's prelinked injector reject that
layout.  `macho2kext.py` converts the link result into the classic IOKit kext
format used by real kexts (Lilu, VirtualSMC, ...):

- sets `MH_KEXT_BUNDLE` and keeps only the three `LC_SEGMENT_64` commands plus
  `LC_SYMTAB`, `LC_DYSYMTAB` and `LC_UUID`;
- translates the bind / weak-bind / lazy-bind streams into the external
  relocation table (`LC_DYSYMTAB.extreloff/nextrel`), with the image-relative
  address of each pointer slot;
- translates the rebase stream into the local relocation table
  (`locreloff/nlocrel`), referencing the section that contains each pointer
  slot's target, not the slot's own section;
- zeroes the bound pointer slots (classic relocations add the resolved symbol
  value to the slot content);
- removes undefined symbols that no bind references (notably
  `dyld_stub_binder`) and clears the indirect symbol table and the `reserved1`
  fields of pointer/stub sections.

The kext links against the kernel only, so `build.sh` also generates
`libkmod_stub.c` with the `libkmod.a` helpers the kernel expects (`_start` /
`_stop` dispatching through `_realmain`/`_antimain`, plus
`OSKextGetCurrentIdentifier` / `OSKextGetCurrentVersionString` /
`OSKextGetCurrentLoadTag`).  Without it a plain `ld64.lld -bundle` with
`-undefined dynamic_lookup` silently leaves newly added core symbols unresolved
and the kext crashes on the first call into a new driver.

`kmod_info.c` also provides the two libSystem symbols the toolchain references:
a no-op `___cxa_atexit` (kexts are never unloaded) and `fma` implemented with
the hardware `vfmadd213sd` instruction (needed by Rust `compiler_builtins`).

```sh
DARWIN_SDK=/path/to/MacOSX.sdk ./build.sh   # -> ./evcore.kext
```

## Loading

Two routes work:

- **Prelinked kext via OpenCore** (`Kernel/Add` in `config.plist`, `Enabled =
  true`): OpenCore injects `evcore.kext` into the boot kernel collection.  The
  category `evcore` lets it start alongside `AppleVirtIO`; verified on real
  macOS 14 (`boot-evcore*.img` test image, see below).
- **PureDarwin `kc-builder`**: add the bundle with `-kext` and replace
  `/EFI/BOOT/kernel` on the ESP, or copy the bundle to
  `/System/Library/Extensions/evcore.kext` for the PureDarwin test.

On real macOS 14 (SIP enabled, release kernel) `kmutil load -p` of an unsigned
`/Library/Extensions/evcore.kext` is rejected with `KMErrorDomain Code=27`
(not approved / requires user approval); the OpenCore `Kernel/Add` route
bypasses that because the kext is part of the boot KC.

## Test

- PureDarwin: `evcore_test.py` boots the PureDarwin disk over AHCI and reads
  `dmesg` via the agent.
- Real macOS 14: `evcore_test_real.py` boots a macOS 14 disk with an OpenCore
  ESP whose `Kernel/Add` injects `evcore.kext` (with the verbose serial console
  turned off so COM1 carries only the report), attaches one modern
  (non-transitional) scratch device of each type plus a `virtserialport` with a
  host-side Unix socket, and checks five PASS lines in the COM1 report:

```
blk id=1042 ... -> BLK_TEST PASS
rng id=1044 ... -> RNG_TEST PASS
balloon id=1045 ... -> BALLOON_TEST PASS
net id=1041 ... -> NET_TEST PASS
serial id=1043 init=0 port=1 -> SERIAL_TEST PASS
```

Run it from the `kvmfs` pod (it needs KVM, the macOS disk and the OpenCore ESP
image):

```sh
kubectl exec -n sandbox kvmfs -- bash -c \
  'pkill -9 -x qemu-system-x86; python3 -u /tmp/evcore_mac_real.py'
```

Two macOS-specific details discovered on the real system:

- OpenCore's `Kernel/Add` entry must point at `Contents/MacOS/evcore` and
  `Contents/Info.plist`; the binary must be `MH_KEXT_BUNDLE` with external and
  local relocations (see `macho2kext.py`), otherwise OpenCore reports
  `OC: Prelinked injection evcore.kext ... - Invalid Parameter`.
- The kext's `IOKitPersonalities` entry needs an `IOMatchCategory` that differs
  from the default (`AppleVirtIO` registers without one and claims the same
  devices); without it the instances are probed but never started.

## Darwin virtio-gpu (EvIoGpu) — booting macOS without VGA

`EvIoGpu` is a second IOFramebuffer implementation in `evcore.kext` bound to
virtio-gpu PCI `1af4:1050`. It exposes the driver-owned contiguous framebuffer
DMA page as the IOFramebuffer aperture, so WindowServer/IOKit draw straight into
the pages the virtio-gpu resource is backed by.

Key pieces (verified on macOS 14.8.9, q35, `display.device = "virtio-gpu"`,
no VGA device):

- **Match against IONDRVFramebuffer**: `EvIoGpu::probe()` sets
  `AAPL,iokit-ignore-ndrv` on the PCI provider before returning, which makes
  `IONDRVFramebuffer::probe()` return NULL; no IONDRV instance is created and
  there is no IOKit registry busy-timeout. `IOMatchCategory = EvIoGpu`.
- **VBL protocol**: `registerForInterruptType(kIOFBVBLInterruptType, ...)`
  stores the callback; a 16 ms kernel thread calls `vblTick()`, which flushes
  changed rows and then invokes the VBL callback (`IOFramebuffer::handleVBL`).
- **Dirty-band flush**: the framebuffer is hashed in 16-row bands; only bands
  whose hash changed are flushed, coalesced into row ranges and sent with
  `virtio_gpu_flush_rect()` (`TRANSFER_TO_HOST_2D` + `RESOURCE_FLUSH` with the
  matching rect/offset) instead of a full-frame transfer.
- **Personalities in `Info.plist`**: `evio_gpu` (bound to `1af4:1050`,
  `IOMatchCategory = EvIoGpu`) and `evcore` (bound to `1af4:1043` virtio-serial,
  `1af4:106a` evio-channel and `1af4:106b` evio-shmem, `IOMatchCategory =
  evcore`), plus `evio_blk` (`EvIoBlkDriver`, `1af4:1042`) and `evio_net`
  (`EvIoNetDriver`, `1af4:1041`).  All four personalities are enabled: evio-blk
  registers an `IOBlockStorageDevice` (`/dev/disk*`) and evio_net an
  `IOEthernetController` (`en*`) alongside EvIoGpu and the Evcore EVRP/evio
  personality.

### Injecting into an existing macOS 14 disk (no OpenCore, no VGA)

1. Copy the disk to a scratch raw file (never edit the published disk).
2. Boot with `display.device = "virtio-gpu"` and the custom `xnu-loader`
   (CSR active config `0x3E7`, see `easy-hypervisor` `loader/macos-xnu`).
3. In the guest, install the kext under `/Library/Extensions/evcore.kext`
   (root:wheel) and run:
   `kmutil load -z --bundle-path /Library/Extensions/evcore.kext`
   (it reports "requires a reboot"; `kernelmanagerd` rebuilds
   `/Library/KernelCollections/AuxiliaryKernelExtensions.kc` to include
   `org.easydev.driver.evcore`).
4. Power off, boot the same disk again: the kernel loads the rebuilt AuxKC,
   EvIoGpu binds `display@1`, registers `EvIoGpu/display0/AppleDisplay`, and the
   desktop is rendered through virtio-gpu.

Known follow-ups: host `virtio_gpu.rs` still copies the whole backing on
TRANSFER/FLUSH (rect/offset not yet honored).
