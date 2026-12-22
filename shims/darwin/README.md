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
(virtio-blk / rng / balloon / net / serial) and logs the results through
`IOLog()` (`evcore: ... -> BLK_TEST PASS`, etc.).

## Build

No Xcode toolchain is needed: `clang++ -target x86_64-apple-darwin -fapple-kext`
compiles the C++ shim and `ld64.lld` links an `MH_BUNDLE` (the same layout
PureDarwin's `cmake/kext.cmake` expects, linked against the SDK `libkmod.a` and
the `libSystem.tbd` stub). The Rust core is built with a custom
`x86_64-apple-macosx` target spec (`darwin-kernel.json`) via `-Z build-std`.

```sh
DARWIN_SDK=/path/to/MacOSX.sdk ./build.sh   # -> ./evcore.kext
```

## Installing into the boot kernel collection

PureDarwin boots from a kernel collection built by `kc-builder`
(`github.com/PureDarwin/kc-tools`): the `evcore.kext` bundle is added with
`-kext`, and the resulting collection replaces `/EFI/BOOT/kernel` on the ESP.
The `evcore.kext` bundle is also copied to
`/System/Library/Extensions/evcore.kext`.

## Test

`evcore_test.py` boots the PureDarwin disk over AHCI (so the boot disk does not
claim a virtio-blk device), attaches virtio-blk / rng / balloon / net / serial
and reads `dmesg` via the agent:

```
evcore: blk ... -> BLK_TEST PASS
evcore: rng ... -> RNG_TEST PASS
evcore: balloon ... -> BALLOON_TEST PASS
evcore: net ... -> NET_TEST PASS
evcore: serial ... -> SERIAL_TEST PASS
```
