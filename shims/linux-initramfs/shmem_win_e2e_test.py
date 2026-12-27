#!/usr/bin/env python3
"""evio-shmem v1 window-protocol end-to-end test under ehyp.

Boots the Linux initramfs (shmem_e2e=1) with a file-backed evio-shmem window. The guest:
  * initialises the v1 WindowHeader (ESM1) and publishes one g2h descriptor (kind=FILE) with
    payload at data_off + 0x400, rings the doorbell;
  * also writes the legacy marker at 0x1000 and waits for the legacy host reply at 0x2000.
The host (this script, after the VM is up) reads the header + descriptor from the backing file,
validates them, writes a host reply payload at data_off + 0x800 and posts an h2g descriptor,
then the guest consumes it and reports PASS.
"""
import mmap
import os
import pathlib
import shutil
import struct
import subprocess
import sys
import time

GUEST_PAYLOAD = b"GUEST-SHMEM-E2E-PAYLOAD-0123456789\x00"
HOST_PAYLOAD = b"HOST-SHMEM-E2E-REPLY-9876543210\x00"
GUEST_OFF = 0x1000
HOST_OFF = 0x2000

HDR = struct.Struct("<IIIIQQQQQIIIIIIIIIIII32s")  # 4*4 + 5*8 + 11*4 + 32 = 16+40+44+32=132? check below
DESC = struct.Struct("<QIIIII32s")  # 8+20+32 = 60 -> with pad 4 => 64

WIN_MAGIC = 0x314D5345
WIN_VERSION = 1
DESC_F_HOST_OWNED = 1
DESC_F_DONE = 2
KIND_FILE = 1
KIND_EVRP = 3


def parse_hdr(raw):
    # 128-byte header fields, little-endian
    (magic, version, flags, hdr_size,
     window_size, data_off, data_len, g2h_ring_off, h2g_ring_off,
     ring_entries, desc_size,
     g2h_head, g2h_tail, h2g_head, h2g_tail,
     g2h_credit, h2g_credit, max_chunk, generation) = struct.unpack_from("<IIIIQQQQQIIIIIIIIII", raw, 0)
    return dict(magic=magic, version=version, flags=flags, hdr_size=hdr_size,
                window_size=window_size, data_off=data_off, data_len=data_len,
                g2h_ring_off=g2h_ring_off, h2g_ring_off=h2g_ring_off,
                ring_entries=ring_entries, desc_size=desc_size,
                g2h_head=g2h_head, g2h_tail=g2h_tail, h2g_head=h2g_head, h2g_tail=h2g_tail,
                g2h_credit=g2h_credit, h2g_credit=h2g_credit, max_chunk=max_chunk,
                generation=generation)


def main() -> int:
    work = pathlib.Path(os.environ.get("WORK", "/work/val-linux-shmem"))
    ehyp = os.environ.get("EHYP", "/work/repos/easy-hypervisor/target/release/ehyp")
    kernel = os.environ.get("KERNEL")
    if not kernel:
        for cand in (f"/boot/vmlinuz-{os.uname().release}", "/boot/vmlinuz"):
            if os.path.exists(cand):
                kernel = cand
                break
    initrd = os.environ.get("INITRD", "/work/val-linux-shmem-initrd.cpio.gz")
    if not kernel or not os.path.exists(initrd):
        print("missing kernel/initrd", file=sys.stderr)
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
        fd = os.open(window, os.O_RDWR)
        m = mmap.mmap(fd, 0, mmap.MAP_SHARED, mmap.PROT_READ | mmap.PROT_WRITE)
        hdr = parse_hdr(m[:128])
        print("header:", {k: hex(v) if isinstance(v, int) else v for k, v in hdr.items()}, flush=True)
        ok = True
        if hdr["magic"] != WIN_MAGIC or hdr["version"] != WIN_VERSION:
            print("bad header magic/version", file=sys.stderr); ok = False
        if hdr["window_size"] != 16 << 20 or hdr["desc_size"] != 64 or hdr["ring_entries"] != 256:
            print("bad geometry", file=sys.stderr); ok = False
        # g2h descriptor 0
        doff = hdr["g2h_ring_off"]
        off, ln, flags, seq, kind, status = struct.unpack_from("<QIIIIi", m, doff)
        payload_off = hdr["data_off"] + off
        got = bytes(m[payload_off:payload_off + ln])
        print(f"g2h desc0 off={off:#x} len={ln} kind={kind} seq={seq} flags={flags:#x} status={status} payload={got!r}", flush=True)
        if kind != KIND_FILE or status != 0 or got != b"GUEST-SHMEM-E2E-WIN-0123456789\x00":
            print("g2h descriptor/payload mismatch", file=sys.stderr); ok = False
        # guest->host legacy marker at 0x1000
        got2 = bytes(m[GUEST_OFF:GUEST_OFF + len(GUEST_PAYLOAD)])
        if got2 != GUEST_PAYLOAD:
            print(f"guest->host legacy mismatch: {got2!r}", file=sys.stderr); ok = False
        else:
            print("guest->host legacy ok", flush=True)
        # host->guest: write reply payload + descriptor into h2g ring, and legacy marker at 0x2000
        reply = b"HOST-SHMEM-WIN-REPLY-9876543210\x00"
        roff = 0x800
        m[hdr["data_off"] + roff:hdr["data_off"] + roff + len(reply)] = reply
        h2g_off = hdr["h2g_ring_off"]
        struct.pack_into("<QIIIIiI", m, h2g_off, roff, len(reply), 0, 0, KIND_EVRP, 0, 0)
        # bump h2g_head and reduce h2g_credit in the header
        struct.pack_into("<I", m, 72, hdr["h2g_head"] + 1)
        struct.pack_into("<I", m, 84, hdr["h2g_credit"] - len(reply))
        m[HOST_OFF:HOST_OFF + len(HOST_PAYLOAD)] = HOST_PAYLOAD
        m.flush()
        os.close(fd)
        print("host->guest posted h2g desc + legacy reply", flush=True)
        deadline = time.time() + 15
        while time.time() < deadline:
            text = serial.read_text(errors="replace")
            if b"SHMEM_E2E PASS" in serial.read_bytes():
                break
            time.sleep(0.25)
        text = serial.read_text(errors="replace")
        for line in text.splitlines():
            if "SHIM:" in line:
                print(line, flush=True)
        passed = ("SHIM: SHMEM_E2E PASS" in text and
                  "SHIM: shmem_win produce ok" in text and
                  "SHIM: shmem_win consume h2g ok" in text)
        if not passed:
            ok = False
        print("SHMEM_WIN_E2E PASS" if ok else "SHMEM_WIN_E2E FAIL")
        return 0 if ok else 1
    finally:
        if proc.poll() is None:
            proc.kill()
            proc.wait()


if __name__ == "__main__":
    sys.exit(main())
