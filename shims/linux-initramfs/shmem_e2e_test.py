#!/usr/bin/env python3
"""evio-shmem (1af4:106b) end-to-end data-plane test.

Boots a minimal Linux initramfs (shims/linux-initramfs/init built with
`shmem_e2e=1` support) under `ehyp serve --standalone` with a file-backed
evio-shmem window, then verifies both directions of the shared-memory data
plane:

  guest -> host : the guest writes GUEST_PAYLOAD at window offset 0x1000 and
                  rings the doorbell (`evio_shmem_notify`); the host reads the
                  same bytes directly from the backing file / shared mapping.
  host -> guest : the host writes HOST_PAYLOAD at offset 0x2000; the guest sees
                  it in the mapped window, acks with another doorbell and
                  prints `SHIM: SHMEM_E2E PASS`.

Env:
  KERNEL   Linux bzImage (default /boot/vmlinuz-$(uname -r) if present)
  INITRD   initramfs built from shims/linux-initramfs (Makefile)
  EHYP     ehyp binary (default /work/repos/easy-hypervisor/target/release/ehyp)
  WORK     scratch dir (default /work/val-linux-shmem)
"""
import mmap
import os
import pathlib
import shutil
import subprocess
import sys
import time

GUEST_PAYLOAD = b"GUEST-SHMEM-E2E-PAYLOAD-0123456789\x00"
HOST_PAYLOAD = b"HOST-SHMEM-E2E-REPLY-9876543210\x00"
GUEST_OFF = 0x1000
HOST_OFF = 0x2000


def main() -> int:
    work = pathlib.Path(os.environ.get("WORK", "/work/val-linux-shmem"))
    ehyp = os.environ.get("EHYP", "/work/repos/easy-hypervisor/target/release/ehyp")
    kernel = os.environ.get("KERNEL")
    if not kernel:
        rel = os.uname().release
        for cand in (f"/boot/vmlinuz-{rel}", "/boot/vmlinuz"):
            if os.path.exists(cand):
                kernel = cand
                break
    initrd = os.environ.get("INITRD", "/work/val-linux-shmem-initrd.cpio.gz")
    if not kernel or not os.path.exists(kernel):
        print("no Linux bzImage; set KERNEL", file=sys.stderr)
        return 2
    if not os.path.exists(initrd):
        print(f"missing initrd {initrd} (build shims/linux-initramfs/init)", file=sys.stderr)
        return 2

    shutil.rmtree(work, ignore_errors=True)
    (work / "wd").mkdir(parents=True)
    (work / "empty.raw").write_bytes(b"")

    window = work / "window.bin"
    cfg = work / "machine.toml"
    cfg.write_text(f'''machine = "q35"
memory_mib = 512
vcpus = 1
work_dir = "{work}/wd"
serial_log = "{work}/serial.log"
kernel = "{kernel}"
initrd = "{initrd}"
cmdline = "console=ttyS0 rdinit=/init panic=-1 shmem_e2e=1 initcall_blacklist=virtio_mmio_init,virtio_pci_init"
irqchip = "kernel"
[[disks]]
path = "{work}/empty.raw"
overlay = false
[display]
device = "none"
sercon = true
[acpi]
tables = true
[virtio.evio-shmem]
enabled = true
size_mib = 16
path = "{window}"
''')

    log = work / "serve.log"
    proc = subprocess.Popen(
        [ehyp, "serve", "--standalone", "--config", str(cfg), "--listen", "127.0.0.1:5995"],
        stdout=open(log, "wb"), stderr=subprocess.STDOUT, stdin=subprocess.DEVNULL,
        start_new_session=True,
    )
    ok = False
    try:
        serial = work / "serial.log"
        deadline = time.time() + 60
        guest_wrote = False
        while time.time() < deadline:
            if serial.exists() and b"wrote offset=0x1000" in serial.read_bytes():
                guest_wrote = True
                break
            time.sleep(0.25)
        if not guest_wrote:
            print("guest never wrote the shared window", file=sys.stderr)
            return 1
        # guest -> host: read the backing file directly
        got = open(window, "rb").read()[GUEST_OFF:GUEST_OFF + len(GUEST_PAYLOAD)]
        if got != GUEST_PAYLOAD:
            print(f"guest->host mismatch: {got!r}", file=sys.stderr)
            return 1
        print(f"guest->host ok: {got.rstrip(chr(0).encode())!r}", flush=True)
        # host -> guest: write into the shared mapping
        fd = os.open(window, os.O_RDWR)
        m = mmap.mmap(fd, 0, mmap.MAP_SHARED, mmap.PROT_READ | mmap.PROT_WRITE)
        m[HOST_OFF:HOST_OFF + len(HOST_PAYLOAD)] = HOST_PAYLOAD
        m.flush()
        os.close(fd)
        print("host->guest wrote reply at 0x2000", flush=True)
        deadline = time.time() + 15
        while time.time() < deadline:
            if b"SHMEM_E2E PASS" in serial.read_bytes():
                ok = True
                break
            time.sleep(0.25)
        text = serial.read_text(errors="replace")
        for line in text.splitlines():
            if "SHIM:" in line:
                print(line, flush=True)
        print("SHMEM_E2E PASS" if ok else "SHMEM_E2E FAIL")
        return 0 if ok else 1
    finally:
        if proc.poll() is None:
            proc.kill()
            proc.wait()


if __name__ == "__main__":
    sys.exit(main())
