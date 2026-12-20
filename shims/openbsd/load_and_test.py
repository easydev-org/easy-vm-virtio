#!/usr/bin/env python3
"""OpenBSD end-to-end test for the portable Rust virtio core + OpenBSD built-in driver shim.

OpenBSD has no loadable kernel module framework, so `evcore.c` + `virtio_core_kmod.o` are
linked into the EASYFSMOD_MP kernel (see Makefile). Boot the resulting FileOS OpenBSD 8.0 disk
under QEMU q35 with a modern virtio-serial PCI function (1af4:1043) and speak the private EVRP
RPC protocol over the virtio-serial chardev socket, verifying PING/INFO/STAT/READ/WRITE/LIST/
SHUTDOWN.

Env:
  DISK   OpenBSD raw disk with the evcore-enabled kernel (default /tmp/cache/disk-openbsd.raw)
  CPU    QEMU CPU model (default Skylake-Client-v4)
  WORK   scratch dir (default /tmp/evcore-ob-test)
"""
import os, pathlib, shutil, socket, struct, sys, time

DISK = os.environ.get("DISK", "/tmp/cache/disk-openbsd.raw")
CPU = os.environ.get("CPU", "Skylake-Client-v4")
WORK = pathlib.Path(os.environ.get("WORK", "/tmp/evcore-ob-test"))
SOCK = str(WORK / "serial.sock")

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

    def recv_frame(self, timeout=20):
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
    WORK.mkdir(parents=True, exist_ok=True)
    try:
        os.unlink(SOCK)
    except FileNotFoundError:
        pass
    srv = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    srv.bind(SOCK)
    srv.listen(1)

    sys.path.insert(0, os.environ.get("FILEOS_PY", "/root/easy-vm-filemod"))
    from fileos.launch import Appliance

    vmwork = WORK / "vm"
    shutil.rmtree(vmwork, ignore_errors=True)
    vmwork.mkdir(parents=True)
    a = Appliance(
        vmwork,
        kernel=None,
        appliance_disk=DISK,
        target=None,
        machine="q35,accel=kvm,vmport=off",
        boot_mode="firmware",
        hotplug_usb=True,
        usb_ctrl="qemu-xhci",
        mem_mib=2048,
        smp=1,
        accel="kvm",
        cpu=CPU,
        ovmf_code="/usr/share/OVMF/OVMF_CODE_4M.fd",
        ovmf_vars="/usr/share/OVMF/OVMF_VARS_4M.fd",
        extra=[
            "-chardev", "socket,id=ser0,path=%s,server=off" % SOCK,
            "-device", "virtio-serial-pci-non-transitional",
            "-device", "virtserialport,chardev=ser0,name=fileos",
        ],
    )
    ok = False
    conn = None
    try:
        a.start(agent_timeout=180)
        print("guest booted", flush=True)
        rc, out = a.agent().exec("uname -a; dmesg | grep -i evcore | tail -20", timeout=30)
        print("guest:", out.strip(), flush=True)

        srv.settimeout(30)
        conn, _ = srv.accept()
        conn.settimeout(10)
        c = Conn(conn)
        rp = c.call(PING)
        assert rp == b"", rp
        print("RPC PING ok", flush=True)
        rp = c.call(INFO)
        osn, off = dec_blob(rp, 0)
        ver, off = dec_blob(rp, off)
        print("RPC INFO:", osn.decode(), ver.decode(), flush=True)
        assert osn == b"openbsd", osn
        rp = c.call(FS_STAT, enc_blob(b"/etc/rc.conf"))
        rc, size, mode = struct.unpack_from("<iQI", rp, 0)
        print("RPC STAT /etc/rc.conf rc=%d size=%d mode=%o" % (rc, size, mode), flush=True)
        assert rc == 0 and size > 0
        rp = c.call(FS_READ, enc_blob(b"/etc/rc.conf") + struct.pack("<QI", 0, 4096))
        rc = struct.unpack_from("<i", rp, 0)[0]
        data, off = dec_blob(rp, 4)
        print("RPC READ rc=%d data=%r" % (rc, data[:120]), flush=True)
        assert rc == 0 and b"rc_configured" in data
        rp = c.call(FS_WRITE, enc_blob(b"/tmp/rpc_written.txt") + struct.pack("<Q", 0) +
                    enc_blob(b"written by host via evcore\n"))
        rc, written = struct.unpack_from("<iI", rp, 0)
        print("RPC WRITE rc=%d written=%d" % (rc, written), flush=True)
        assert rc == 0 and written == len(b"written by host via evcore\n")
        rp = c.call(FS_READ, enc_blob(b"/tmp/rpc_written.txt") + struct.pack("<QI", 0, 64))
        rc = struct.unpack_from("<i", rp, 0)[0]
        data, off = dec_blob(rp, 4)
        print("RPC READ-BACK rc=%d data=%r" % (rc, data), flush=True)
        assert rc == 0 and data == b"written by host via evcore\n"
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
        assert rc == 0 and "etc" in names and "tmp" in names
        rp = c.call(FS_STAT, enc_blob(b"/nope"))
        rc = struct.unpack_from("<i", rp, 0)[0]
        print("RPC STAT missing rc=%d" % rc, flush=True)
        assert rc < 0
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
        try: a.stop()
        except Exception: pass
    print("OPENBSD_RPC_TEST", "PASS" if ok else "FAIL", flush=True)
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
