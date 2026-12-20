#!/usr/bin/env python3
"""FreeBSD end-to-end test for the portable Rust virtio core + FreeBSD kmod shim `evcore.ko`.

Boots the FileOS FreeBSD 15.2 disk under QEMU q35 with a modern virtio-serial PCI function
(1af4:1043), copies `evcore.ko` into the guest through the existing agent and kldloads it, then
speaks the private EVRP RPC protocol over the virtio-serial chardev socket (no agent involved in
this path) and verifies PING/INFO/STAT/READ/WRITE/LIST/SHUTDOWN.

Env:
  DISK       FreeBSD raw disk to boot (default /tmp/cache/disk-freebsd.raw)
  KO         evcore.ko to load (default ./evcore.ko)
  CPU        QEMU CPU model (default Skylake-Client-v4)
  WORK       scratch dir (default /tmp/evcore-test)
"""
import os, pathlib, shutil, socket, struct, subprocess, sys, time

DISK = os.environ.get("DISK", "/tmp/cache/disk-freebsd.raw")
KO = os.environ.get("KO", os.path.join(os.path.dirname(os.path.abspath(__file__)), "evcore.ko"))
CPU = os.environ.get("CPU", "Skylake-Client-v4")
WORK = pathlib.Path(os.environ.get("WORK", "/tmp/evcore-test"))
SOCK = str(WORK / "serial.sock")
CONSOLE = str(WORK / "console.log")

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
    for p in (SOCK, CONSOLE):
        try:
            os.unlink(p)
        except FileNotFoundError:
            pass
    # start the listening chardev socket before QEMU uses server=off client connect
    srv = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    srv.bind(SOCK)
    srv.listen(1)

    # The guest agent path is only used to copy the .ko into the guest and kldload it.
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
        mem_mib=1024,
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
        print("guest booted, agent connected", flush=True)
        rc, out = a.agent().exec("uname -a", timeout=30)
        print("uname:", out.strip(), flush=True)
        ko = pathlib.Path(KO).read_bytes()
        a.agent().write("/tmp/evcore.ko", ko)
        rc, out = a.agent().exec(
            "kldload -v /tmp/evcore.ko; echo KLD_RC=$?; kldstat | tail -5; dmesg | tail -25",
            timeout=60)
        print("kldload output:\n%s" % out, flush=True)
        if "KLD_RC=0" not in out:
            raise SystemExit("kldload failed")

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
        assert osn == b"freebsd", osn
        rp = c.call(FS_STAT, enc_blob(b"/etc/rc.conf"))
        rc, size, mode = struct.unpack_from("<iQI", rp, 0)
        print("RPC STAT /etc/rc.conf rc=%d size=%d mode=%o" % (rc, size, mode), flush=True)
        assert rc == 0 and size > 0
        rp = c.call(FS_READ, enc_blob(b"/etc/rc.conf") + struct.pack("<QI", 0, 4096))
        rc = struct.unpack_from("<i", rp, 0)[0]
        data, off = dec_blob(rp, 4)
        print("RPC READ rc=%d data=%r" % (rc, data[:120]), flush=True)
        assert rc == 0 and b"hostname" in data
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
        if not ok and pathlib.Path(CONSOLE).exists():
            print("--- console tail ---")
            for l in pathlib.Path(CONSOLE).read_text(errors="replace").splitlines()[-40:]:
                print(l[:200])
    print("FREEBSD_RPC_TEST", "PASS" if ok else "FAIL", flush=True)
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
