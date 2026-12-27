# Windows evio-snd PnP driver (`evio-snd.sys`, x86_64)

A WDM function driver for the virtio-snd modern PCI function (`1af4:1059`,
`0x1040 + VIRTIO_ID_SND=25`, revision 1), driving the shared Rust virtio-snd
core (`virtio_snd_*` C ABI in `crates/virtio-core`).

- `evio_snd.c`: `DriverEntry` registers the PnP driver and creates the control
  device `\Device\EvioSnd` (`\DosDevices\EvioSnd`). `AddDevice` attaches an FDO
  to the PCI PDO; `IRP_MN_START_DEVICE` maps BAR0 (modern 0x4000) / BAR1
  (MSI-X 0x2000), calls `virtio_snd_init_pci` and reports the stream counts.
  IOCTLs:
  - `0x00222000` query: `{ready, jacks, streams, chmaps, controls, feats_lo}`
  - `0x00222004` play silence: in `{stream_id, frames}` -> out `{rc}`
  - `0x00222008` PCM info: in `{stream_id}` -> out `{rc, direction, features,
    chmin, chmax, formats_lo, formats_hi, rates_lo, rates_hi}`
  - `0x0022200c` self-test: setup + start + play + stop + release -> out
    `{setup, start, play, stop, release, sid}`
- `evio-snd.inf`: `Class=MEDIA` PnP INF matching `PCI\VEN_1AF4&DEV_1059`.
- A diagnostic report is written to `C:\evio-snd-report.txt` on start.

## Build

Same toolchain as `../evio-net` (clang-cl + GNU ld + WDK 10.0.26100 headers,
mingw-w64 `libntoskrnl.a`/`libhal.a`, `../virtio_core_x86_64.a`).

```sh
./build.sh
```

## Verified (Windows 11 VM val-win-snd, 2026-12-27)

- Host q35 exposes `[virtio.snd] enabled = true, sink = "dummy"` at `0:9.0`
  (device 1af4:1059).
- `evio-snd.cat` generated in-guest and signed with the leaf2/CA test cert;
  `pnputil /add-driver C:\evio-snd\evio-snd.inf /install` binds the device as
  **"Easy Hypervisor evio-snd Audio Device"** (Class MEDIA, Status Started).
- `C:\evio-snd-report.txt`: `START_DEVICE bus=0 slot=9 init_rc=0 hw_start=0
  counts_rc=0 streams=1 chmaps=1`.
- `\\.\EvioSnd` test: `pcm_info` rc=0 (direction=0, channels 1..2,
  formats=`0x00000000000a0830`, rates=`0x2fe`); self-test
  `setup=0 start=0 play=0 stop=0 release=0` (256 frames of silence played).
