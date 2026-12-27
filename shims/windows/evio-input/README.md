# Windows evio-input PnP driver (`evio-input.sys`, x86_64)

A WDM function driver for the virtio-input modern PCI functions
(`1af4:1052`, `0x1040 + VIRTIO_ID_INPUT=18`, revision 1), driving the shared
Rust virtio-input core (`virtio_input_*_inst` multi-instance C ABI in
`crates/virtio-core`).

- `evio_input.c`: `DriverEntry` registers the PnP driver and creates the
  control device `\Device\EvioInput` (`\DosDevices\EvioInput`). `AddDevice`
  attaches an FDO to each PCI PDO; `IRP_MN_START_DEVICE` maps BAR0 (modern
  0x4000) / BAR1 (MSI-X 0x2000), allocates a virtio-input instance and calls
  `virtio_input_init_pci_inst`. IOCTLs (on the first bound instance):
  - `0x00222000` query: `{ready, feats_lo, feats_hi, has_key, name[64]}`
  - `0x00222004` read event: out `{rc, type, code, value}`
  - `0x00222008` wait event: in `{timeout_us}` -> out `{rc, type, code, value}`
  - `0x0022200c` evbits: in `{ev_type}` -> out `{rc, bitmap[128]}`
- `evio-input.inf`: `Class=System` PnP INF matching `PCI\VEN_1AF4&DEV_1052`.
- A diagnostic report is written to `C:\evio-input-report.txt` on start.

## Host side

`[virtio.input] enabled = true` on q35 places a keyboard (`0:9.0`) and a
tablet (`0:10.0`) as modern virtio-input PCI functions (`VirtioInput`
implements `VirtioDevice`; VNC input events are pushed to all PCI
virtio-input devices and flushed each loop).

## Build

Same toolchain as `../evio-net` (clang-cl + GNU ld + WDK 10.0.26100 headers,
mingw-w64 `libntoskrnl.a`/`libhal.a`, `../virtio_core_x86_64.a`).

```sh
./build.sh
```

## Verified (Windows 11 VM val-win-input, 2026-12-27)

- Host q35 plan: `virtio-input@0:9.0`, `virtio-input-tab@0:10.0`.
- `evio-input.cat` generated in-guest and signed with the leaf2/CA test cert;
  `pnputil /add-driver C:\evio-input\evio-input.inf /install` binds both
  functions (instance `...3&267a616a&0&48` keyboard, `...&0&50` tablet).
- `C:\evio-input-report.txt`: keyboard `inst=0` name `easy-hypervisor-keyboard`,
  tablet `inst=1` name `easy-hypervisor-tablet`, both `init_rc=0`.
- `\\.\EvioInput` test: `query ready=1 has_key=1`, `evbits EV_KEY rc=0`
  (nonzero bitmap), `read rc=0`.
