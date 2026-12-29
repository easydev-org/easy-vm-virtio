#!/usr/bin/env python3
"""QEMU microvm end-to-end test for the private RPC protocol over virtio-serial.

The guest initramfs `init` runs in RPC mode (`rpc=1` on the kernel command line): it starts the
Rust `virtio_rpc_init` server over the named virtio-serial port and exposes file operations to
the host. This script connects to the QEMU chardev socket, sends EVRP frames and checks replies.
"""
import os, pathlib, socket, struct, subprocess, sys, time

ACCEL = os.environ.get("ACCEL", "kvm")
WORK = os.environ.get("WORK", "/tmp/virtio_test")

KERNEL = os.environ.get("KERNEL", os.path.join(WORK, "linux-microvm-bzImage"))
INITRD = os.environ.get("INITRD", os.path.join(WORK, "initrd.cpio.gz"))
SOCK = os.environ.get("SOCK", os.path.join(WORK, "serial.sock"))
CONSOLE = os.environ.get("CONSOLE", os.path.join(WORK, "console.log"))
CPU = os.environ.get("CPU", "Skylake-Client-v4")
PCI = os.environ.get("PCI", "0") == "1"

MAGIC = b"EVRP"
PING, INFO, FS_READ, FS_WRITE, FS_STAT, FS_LIST, SHUTDOWN = 1, 2, 3, 4, 5, 6, 7


def enc_frame(kind, seq, payload=b""):
    return MAGIC + bytes([1, kind]) + struct.pack("<II", seq, len(payload)) + payload


def enc_blob(b):
    return struct.pack("<I", len(b)) + b


def dec_blob(d, off):
    n = struct.unpack_from("<I", d, off)[0]
    return d[off + 4:off + 4 + n], off + 4 + n


class Conn:
    def __init__(self, sock):
        self.s = sock
        self.buf = b""
        self.seq = 0

    def recv_frame(self, timeout=10):
        deadline = time.time() + timeout
        while True:
            if len(self.buf) >= 14:
                assert self.buf[:4] == MAGIC, self.buf[:16]
                kind = self.buf[5]
                seq, ln = struct.unpack_from("<II", self.buf, 6)
                if len(self.buf) >= 14 + ln:
                    payload = self.buf[14:14 + ln]
                    self.buf = self.buf[14 + ln:]
                    return kind, seq, payload
            if time.time() > deadline:
                raise TimeoutError("no frame")
            self.s.settimeout(max(0.05, deadline - time.time()))
            try:
                d = self.s.recv(65536)
            except socket.timeout:
                continue
            if not d:
                raise EOFError("connection closed")
            self.buf += d

    def call(self, kind, payload=b""):
        self.seq += 1
        self.s.sendall(enc_frame(kind, self.seq, payload))
        rk, rs, rp = self.recv_frame()
        assert rk == kind and rs == self.seq, (rk, rs, self.seq)
        return rp


def main():
    for p in (SOCK, CONSOLE):
        try:
            os.unlink(p)
        except FileNotFoundError:
            pass
    srv = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    srv.bind(SOCK)
    srv.listen(1)
    cmd = [
        "qemu-system-x86_64",
        "-machine", "microvm,accel=%s,acpi=on,pic=on,rtc=on,pcie=off,graphics=off" % ACCEL,
        "-cpu", CPU, "-smp", "1", "-m", "512",
        "-display", "none", "-no-reboot",
        "-serial", "file:%s" % CONSOLE,
        "-kernel", KERNEL, "-initrd", INITRD,
        "-append", "console=ttyS0 rdinit=/init panic=-1 rpc=1 initcall_blacklist=virtio_mmio_init",
        "-global", "virtio-mmio.force-legacy=false",
        "-device", "virtio-serial-device",
        "-chardev", "socket,id=ser0,path=%s,server=off" % SOCK,
        "-device", "virtserialport,chardev=ser0,name=fileos",
    ]
    if PCI:
        cmd = [
            "qemu-system-x86_64",
            "-machine", "q35,accel=%s,vmport=off" % ACCEL,
            "-cpu", CPU, "-smp", "1", "-m", "512",
            "-display", "none", "-no-reboot",
            "-serial", "file:%s" % CONSOLE,
            "-kernel", KERNEL, "-initrd", INITRD,
            "-append", "console=ttyS0 rdinit=/init panic=-1 rpc=1 pci=1 initcall_blacklist=virtio_pci_driver",
            "-device", "virtio-serial-pci-non-transitional",
            "-chardev", "socket,id=ser0,path=%s,server=off" % SOCK,
            "-device", "virtserialport,chardev=ser0,name=fileos",
        ]
    pathlib.Path(WORK).mkdir(parents=True, exist_ok=True)
    errlog = pathlib.Path(os.path.join(WORK, "qemu.stderr.log"))
    errf = open(errlog, "wb")
    proc = subprocess.Popen(cmd, stderr=errf, stdout=errf)
    srv.settimeout(20)
    conn = None
    ok = False
    try:
        conn, _ = srv.accept()
        c = Conn(conn)
        # PING
        rp = c.call(PING)
        assert rp == b"", rp
        print("RPC PING ok", flush=True)
        # INFO
        rp = c.call(INFO)
        osn, off = dec_blob(rp, 0)
        ver, off = dec_blob(rp, off)
        print("RPC INFO:", osn.decode(), ver.decode(), flush=True)
        assert osn == b"linux"
        # STAT /rpc_test.txt
        rp = c.call(FS_STAT, enc_blob(b"/rpc_test.txt"))
        rc, size, mode = struct.unpack_from("<iQI", rp, 0)
        print("RPC STAT rc=%d size=%d mode=%o" % (rc, size, mode), flush=True)
        assert rc == 0 and size == len(b"hello rpc from guest\n")
        # READ
        rp = c.call(FS_READ, enc_blob(b"/rpc_test.txt") + struct.pack("<QI", 0, 64))
        rc = struct.unpack_from("<i", rp, 0)[0]
        data, off = dec_blob(rp, 4)
        print("RPC READ rc=%d data=%r" % (rc, data), flush=True)
        assert rc == 0 and data == b"hello rpc from guest\n"
        # WRITE new file
        rp = c.call(FS_WRITE, enc_blob(b"/rpc_written.txt") + struct.pack("<Q", 0) + enc_blob(b"written by host\n"))
        rc, written = struct.unpack_from("<iI", rp, 0)
        print("RPC WRITE rc=%d written=%d" % (rc, written), flush=True)
        assert rc == 0 and written == len(b"written by host\n")
        # READ back
        rp = c.call(FS_READ, enc_blob(b"/rpc_written.txt") + struct.pack("<QI", 0, 64))
        rc = struct.unpack_from("<i", rp, 0)[0]
        data, off = dec_blob(rp, 4)
        print("RPC READ-BACK rc=%d data=%r" % (rc, data), flush=True)
        assert rc == 0 and data == b"written by host\n"
        # LIST /
        rp = c.call(FS_LIST, enc_blob(b"/"))
        rc = struct.unpack_from("<i", rp, 0)[0]
        blob, off = dec_blob(rp, 4)
        n = struct.unpack_from("<I", blob, 0)[0]
        names = []
        p = 4
        for _ in range(n):
            name, p = dec_blob(blob, p)
            names.append(name.decode())
        print("RPC LIST rc=%d names=%r" % (rc, sorted(names)), flush=True)
        assert rc == 0 and "rpc_test.txt" in names and "rpc_written.txt" in names
        # STAT missing file -> negative status
        rp = c.call(FS_STAT, enc_blob(b"/nope"))
        rc = struct.unpack_from("<i", rp, 0)[0]
        print("RPC STAT missing rc=%d" % rc, flush=True)
        assert rc < 0
        # SHUTDOWN
        rp = c.call(SHUTDOWN, b"\x00")
        rc = struct.unpack_from("<i", rp, 0)[0]
        print("RPC SHUTDOWN rc=%d" % rc, flush=True)
        assert rc == 0
        ok = True
        conn.close()
    finally:
        if conn:
            try: conn.close()
            except Exception: pass
        srv.close()
        time.sleep(1)
        if proc.poll() is None:
            proc.terminate()
            try: proc.wait(timeout=5)
            except subprocess.TimeoutExpired: proc.kill()
        errf.close()
    console = pathlib.Path(CONSOLE).read_text(errors="replace") if pathlib.Path(CONSOLE).exists() else ""
    if not ok:
        print("--- console tail ---")
        for l in console.splitlines()[-30:]:
            print(l[:200])
    print("RPC_TEST", "PASS" if ok else "FAIL", flush=True)
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
