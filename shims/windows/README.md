# Windows NT WDM driver shim (`evcore.sys`, x86_64)

A single-file Windows WDM kernel driver (`evcore_x86_64.sys`) that drives every
virtio PCI function through the shared Rust core (`crates/virtio-core`, linked
statically) via the C ABI in `shims/common/evcore_abi.h`.  Only 64-bit targets
are supported: Windows x64 and ReactOS x64 (nightly; ReactOS has no 64-bit
release yet, only experimental x64 builds).

The shim implements `HalTable` with WDM primitives:

- PCI enumeration/config space: `HalGetBusDataByOffset` / `HalSetBusDataByOffset`
  with a legacy CF8h/CFCh fallback (ReactOS boot-start drivers run before the
  PCI bus handler registers)
- BAR MMIO: `MmMapIoSpace(MmNonCached)` / `MmUnmapIoSpace`; unassigned BARs of
  hot-plugged devices are placed in a private high-MMIO window
- DMA: `MmAllocateContiguousMemory` (< 4 GiB) + `MmGetPhysicalAddress`
- time: `KeQueryPerformanceCounter` / `KeStallExecutionProcessor`
- report: `\SystemRoot\evcore-report.txt` (or `X:\evcore-report.txt` on early
  boot) plus a plain-text mirror on COM1 (`0x3F8`)

On `DriverEntry()` it scans `1af4:1040..107f`, runs the shared self-tests
(blk, rng, balloon, net, serial) and writes the report.  If the BARs are not
assigned yet (ReactOS PnP assigns them asynchronously) it waits in a system
thread first.

## Build

No WDK needed: mingw-w64 `x86_64-w64-mingw32-gcc` with its DDK headers
(`ddk/wdm.h`, `libntoskrnl.a`, `libhal.a`) and the Rust core built by
`build-rust.sh` (`x86_64-pc-windows-gnu`, `-Z build-std`).

```sh
./build.sh            # -> evcore_x86_64.sys
EVSIGN_CERT=cert.pem EVSIGN_KEY=key.pem ./build.sh   # Authenticode-signed
```

Link flags: `--subsystem native --entry DriverEntry --image-base=0x400000`
(FreeLoader truncates the image base to 32 bits, so the default 0x140000000 is
not loadable by ReactOS; 0x400000 works on both Windows and ReactOS).  Only
`ntoskrnl.exe` and `HAL.dll` are imported.

`evcore.inf` is the optional INF for the standard `drvload`/`pnputil` install
path (needs a signed catalog); a boot-start service registration or
`CreateService` only needs the `.sys` file.  `evload.c` is a small WinPE helper
used by the test to create/start the service (WinPE has no `sc.exe`).

## Test

- **Windows x64 (WinPE)**: `evcore_test.py` boots a remastered FileOS WinPE ISO
  that registers `evcore.sys` as a boot-start service (SYSTEM hive edited with
  `reged`, image signed with a self-signed cert and testsigning enabled in the
  BCD), attaches virtio-blk/rng/balloon/net/serial and reads the report:

```
blk ... -> BLK_TEST PASS
rng ... -> RNG_TEST PASS
balloon ... -> BALLOON_TEST PASS
net ... -> NET_TEST PASS
serial ... -> SERIAL_TEST PASS
```

- **ReactOS x64**: `evcore_reactos_test.py` boots the ReactOS 0.4.17-dev x64
  boot CD (Live image with `evcore.sys` boot-start in its SYSTEM hive).  Since
  FreeLoader hangs on a virtio-blk disk at boot, rng/balloon/net/serial are
  attached at boot and blk is hot-plugged over QMP after the kernel banner; the
  report is read from COM1:

```
RNG_TEST PASS / BALLOON_TEST PASS / NET_TEST PASS / SERIAL_TEST PASS / BLK_TEST PASS
```

- **Windows 11 x64 (real tiny11core)**: `evcore_tiny11_test.py` boots the
  published tiny11core disk (Windows 11 10.0.26200.6584).  Its baked-in
  `easyvm-agent` service dials `172.30.0.1:47590`.  Stage 1 enables
  `testsigning`, installs a test CA into `Root` and `TrustedPublisher`, pushes
  the Authenticode-signed driver, creates the kernel service and reboots the
  guest in place; stage 2 starts the service and reads
  `\Windows\evcore-report.txt` (and the COM1 mirror):

```
blk ... -> BLK_TEST PASS
rng ... -> RNG_TEST PASS
balloon ... -> BALLOON_TEST PASS
net ... -> NET_TEST PASS
serial ... -> SERIAL_TEST PASS
```

  The reboot is required: starting the driver before testsigning is active
  fails with `ERROR_INVALID_IMAGE_HASH` (577).  Scratch devices are attached as
  modern non-transitional functions (1af4:1041..1045); the boot disk stays
  transitional virtio-blk.  The host side of the virtio-serial port must accept
  one connection or QEMU never sends `PORT_OPEN` and `SERIAL_TEST` fails with
  `port=-1`.

- **EVRP over virtio-serial** (`evrp_test.py`): when a modern virtio-serial
  function (1af4:1043) opens a named port, the driver starts the shared EVRP
  RPC server (`virtio_rpc_init` + a system thread polling
  `virtio_serial_poll`/`virtio_rpc_poll`, keeping the `HalTable`/`BarMap` and
  BAR mappings alive).  Files use `ZwCreateFile`/`ZwReadFile`/`ZwWriteFile`/
  `ZwQueryInformationFile`/`ZwQueryDirectoryFile`/`ZwSetInformationFile`, exec
  uses `NtCreateUserProcess` (resolved through the SSDT, since ntoskrnl only
  exports `RtlCreateUserThread`/`ZwCreateProcessEx`) to run `cmd.exe /c ...`
  with stdout/stderr redirected to `C:\\Windows\\Temp\\evcore-*.txt`, and
  shutdown uses `NtShutdownSystem`.  `evrp_test.py` installs the signed driver
  into tiny11core, enables testsigning, reboots, starts the service and speaks
  EVRP (`PING`, `INFO`, `FS_WRITE/READ/STAT/LIST`, `EXEC`/`JOB`).

## EVRP EXEC on Windows: control device + `evcore_exec.exe` service

A kernel driver cannot create a user-mode process reliably (calling
`ZwCreateUserProcess`/`NtCreateUserProcess` from a driver resets the Windows 11
25H2 guest), so EXEC is split between a kernel control device and a normal
Win32 service, the same division of labour as the macOS kext + launchd runner
but over Windows-native device IOCTLs instead of marker files:

- `evcore.sys` creates `\\Device\\EvCoreExec` (symlink `\\DosDevices\\EvCoreExec`).
  `w_proc_spawn` only queues a job (id, timeout, cmd batch script composed from
  env/cwd/shell-or-argv); `w_proc_poll` drains the stdout/stderr buffers that
  the service posts back and reports the exit code / killed flag; `w_proc_kill`
  sets the kill flag.  IOCTLs and structs are in `evcore_exec_abi.h`:
  `EVEXEC_IOCTL_FETCH` (0x00222000), `OUTPUT` (0x00222004), `DONE`
  (0x00222008), `KILLED` (0x0022200C).
- `evcore_exec.exe` (`evcore_exec.c`) is an auto-start Win32 service
  (`EvCoreExec`, `C:\\ProgramData\\EvCoreExec\\evcore_exec.exe`).  It opens
  `\\.\\EvCoreExec`, fetches one job at a time, writes the batch script to a temp
  file and runs `cmd.exe /c <file>` with `CreateProcessW` inside a Job Object,
  streaming stdout/stderr over anonymous pipes back through `OUTPUT` and
  reporting the real exit code through `DONE`.  Timeout or kill calls
  `TerminateJobObject` (whole process tree) and reports status -9.
  `evcore_exec.exe install` registers and starts the service; `run` runs the
  worker in the foreground for debugging.

If the service is not running, EXEC queues the job and times out cleanly
(status -9 after the EVRP timeout) instead of hanging.  Build with `./build.sh`
(also produces `evcore_exec.exe`).
