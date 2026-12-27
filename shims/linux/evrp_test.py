#!/usr/bin/env python3
"""Linux FileOS appliance test for evcore.ko: EVRP + real virtio-blk / virtio-net devices.

Boots the FileOS Linux scratch disk (native busybox, root ext4) under QEMU q35 with
- the boot disk on SATA/AHCI (ide-hd) -> /dev/sda2; the kernel is rebuilt with all in-kernel
  virtio drivers disabled, so only evcore drives the virtio devices,
- a `virtio-blk-pci-non-transitional` (1af4:1042) data disk -> evcore's blk-mq driver must
  publish it as /dev/evio_blkN,
- a `virtio-net-pci-non-transitional` (1af4:1041) NIC -> evcore's net_device driver must
  publish it as evio_netN and pass traffic,
- a `virtio-serial-pci-non-transitional` (1af4:1043) + virtserialport name=fileos -> EVRP.

The module is loaded from /usr/local/bin/evcore.ko inside the root ext4 image; the test
speaks EVRP and also runs shell checks through EVRP EXEC (ls /sys/block, ip link, ping).
"""
import os, pathlib, shutil, socket, struct, subprocess, sys, time

WORK = pathlib.Path(os.environ.get("WORK", "/tmp/evcore-lx-test"))
DISK = os.environ.get("DISK", "/tmp/evcore-linux-scratch.raw")
KO = os.environ.get("KO", os.path.join(os.path.dirname(os.path.abspath(__file__)), "evcore.ko"))
CPU = os.environ.get("CPU", "Skylake-Client-v4")
SOCK = str(WORK / "serial.sock")
CONSOLE = str(WORK / "console.log")

MAGIC = b"EVRP"
PING, INFO, FS_READ, FS_WRITE, FS_STAT, FS_LIST, SHUTDOWN = 1, 2, 3, 4, 5, 6, 7
FS_DELETE, EXEC, EXEC_STATUS, JOB, KILL, AUTH = 8, 9, 10, 11, 12, 13


def enc_frame(kind, seq, payload=b""):
    return MAGIC + bytes([1, kind]) + struct.pack("<II", seq, len(payload)) + payload


def enc_blob(b):
    return struct.pack("<I", len(b)) + b


def dec_blob(d, off):
    n = struct.unpack_from("<I", d, off)[0]
    return d[off + 4:off + 4 + n], off + 4 + n


def enc_exec(shell="", argv=(), cwd="", env=(), timeout=0):
    b = enc_blob(shell.encode())
    b += struct.pack("<I", len(argv))
    for a in argv:
        b += enc_blob(a.encode())
    b += enc_blob(cwd.encode())
    b += struct.pack("<I", len(env))
    for e in env:
        b += enc_blob(e.encode())
    b += struct.pack("<I", timeout)
    return b


def dec_job(rp):
    rc = struct.unpack_from("<i", rp, 0)[0]; off = 4
    state, off = dec_blob(rp, off)
    code = struct.unpack_from("<i", rp, off)[0]; off += 4
    out, off = dec_blob(rp, off)
    err, off = dec_blob(rp, off)
    return rc, state.decode(), code, out, err


class Conn:
    def __init__(self, s):
        self.s = s; self.buf = b""; self.seq = 0

    def call(self, kind, payload=b"", timeout=30):
        self.seq += 1
        self.s.sendall(enc_frame(kind, self.seq, payload))
        dl = time.time() + timeout
        while True:
            if len(self.buf) >= 14:
                k = self.buf[5]
                sq, ln = struct.unpack_from("<II", self.buf, 6)
                if len(self.buf) >= 14 + ln:
                    body = self.buf[14:14 + ln]
                    self.buf = self.buf[14 + ln:]
                    if k == kind and sq == self.seq:
                        return body
            if time.time() > dl:
                raise TimeoutError("no reply")
            self.s.settimeout(max(0.05, dl - time.time()))
            try:
                d = self.s.recv(65536)
            except socket.timeout:
                continue
            if not d:
                raise EOFError("closed")
            self.buf += d


def main():
    WORK.mkdir(parents=True, exist_ok=True)
    for p in (SOCK, CONSOLE):
        try:
            os.unlink(p)
        except FileNotFoundError:
            pass
    blk = WORK / "blk.raw"
    with open(blk, "wb") as f:
        f.truncate(16 * 1024 * 1024)
    srv = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    srv.bind(SOCK)
    srv.listen(4)

    disk = WORK / "disk.raw"
    shutil.copy2(DISK, disk)
    # The FileOS Linux scratch disk is a GPT image: ESP (sectors 2048..133119) +
    # ext4 root (partition 2, sectors 133120..~409566).  Install our evcore.ko into
    # the root ext4 with debugfs, then write the partition back.
    ROOT_OFF = 133120 * 512
    ROOT_LEN = 141540864
    rootimg = WORK / "root.ext4"
    with open(disk, "rb") as f:
        f.seek(ROOT_OFF)
        data = f.read(ROOT_LEN)
    rootimg.write_bytes(data)
    subprocess.run(["debugfs", "-w", "-R", "rm /usr/local/bin/evcore.ko", str(rootimg)],
                   capture_output=True)
    subprocess.run(["debugfs", "-w", "-R", "write %s /usr/local/bin/evcore.ko" % KO, str(rootimg)],
                   capture_output=True)
    with open(disk, "r+b") as f:
        f.seek(ROOT_OFF)
        f.write(rootimg.read_bytes())

    varsfd = WORK / "vars.fd"
    # OVMF NVRAM: use the pre-booted vars template (has the BootOrder/Boot entries needed
    # for the GRUB EFI image to be picked up); the stock OVMF_VARS_4M.fd from OVMF.linux
    # images is enough for fresh boot but not for every firmware build.
    srcvars = os.environ.get("EVCORE_OVMF_VARS", "/tmp/lx_vars.fd")
    shutil.copy2(srcvars if os.path.exists(srcvars) else "/usr/share/OVMF/OVMF_VARS_4M.fd", varsfd)
    cmd = [
        "qemu-system-x86_64", "-machine", "q35,accel=kvm,vmport=off", "-cpu", CPU,
        "-smp", "2", "-m", "1024", "-display", "none",
        "-drive", "if=pflash,format=raw,readonly=on,file=/usr/share/OVMF/OVMF_CODE_4M.fd",
        "-drive", "if=pflash,format=raw,file=%s" % varsfd,
        "-drive", "file=%s,if=none,format=raw,id=target" % disk,
        "-device", "ide-hd,drive=target,bus=ide.0",
        "-drive", "file=%s,if=none,format=raw,id=blk1" % blk,
        "-device", "virtio-blk-pci-non-transitional,drive=blk1",
        "-chardev", "socket,id=ser0,path=%s,server=off" % SOCK,
        "-device", "virtio-serial-pci-non-transitional",
        "-device", "virtserialport,chardev=ser0,name=fileos",
        "-netdev", "user,id=net0,net=10.0.2.0/24,host=10.0.2.2",
        "-device", "virtio-net-pci-non-transitional,netdev=net0,mac=52:54:00:12:34:56",
        "-chardev", "file,id=dbg,path=%s" % CONSOLE,
        "-device", "isa-serial,chardev=dbg",
    ]
    p = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    ok = False
    try:
        srv.settimeout(120)
        conn, _ = srv.accept()
        conn.settimeout(10)
        c = Conn(conn)
        dl = time.time() + 90
        pinged = False
        while time.time() < dl:
            try:
                if c.call(PING, timeout=5) == b"":
                    pinged = True
                    break
            except Exception:
                time.sleep(1)
        print("PING", pinged, flush=True)
        assert pinged
        rp = c.call(INFO)
        osn, off = dec_blob(rp, 0)
        ver, off = dec_blob(rp, off)
        print("INFO", osn, ver, flush=True)
        assert osn == b"linux"

        def sh(cmdline, t=20):
            rp = c.call(EXEC, enc_exec(shell=cmdline, timeout=t))
            rc, pid = struct.unpack_from("<iQ", rp, 0)
            assert rc == 0, rc
            rp = c.call(JOB, struct.pack("<QB", pid, 1), timeout=t + 10)
            rc, state, code, out, err = dec_job(rp)
            return state, code, out, err

        st, code, out, err = sh("ls /dev/evio-blk*; cat /sys/block/evio_blk0/size; ls /sys/class/net; lsmod | grep evcore")
        print("BLK/NET sysfs:", out, err, flush=True)
        assert b"/dev/evio_blk0" in out and b"evio_net0" in out

        st, code, out, err = sh(
            "dd if=/dev/zero bs=4096 count=1 2>/dev/null | tr '\\0' Q > /tmp/q.bin; "
            "dd if=/tmp/q.bin of=/dev/evio_blk0 bs=4096 count=1 seek=32 2>/dev/null; "
            "dd if=/dev/evio_blk0 bs=4096 count=1 skip=32 2>/dev/null | tr -d '\\0' | head -c 8")
        print("BLK write/read:", st, code, out, flush=True)
        assert code == 0 and out.startswith(b"QQQQQQQQ")

        st, code, out, err = sh(
            "ip link set evio_net0 up; ip addr add 10.0.2.15/24 dev evio_net0; "
            "ip route add default via 10.0.2.2 2>/dev/null; ping -c 2 -W 2 10.0.2.2")
        print("NET ping:", st, code, out, err, flush=True)
        assert code == 0 and b"2 packets received" in out

        # EVRP file ops still work
        rp = c.call(FS_WRITE, enc_blob(b"/tmp/evrp.txt") + struct.pack("<Q", 0) + enc_blob(b"hi"))
        assert struct.unpack_from("<iI", rp, 0) == (0, 2)
        rp = c.call(FS_READ, enc_blob(b"/tmp/evrp.txt") + struct.pack("<QI", 0, 16))
        assert struct.unpack_from("<i", rp, 0)[0] == 0 and dec_blob(rp, 4)[0] == b"hi"
        print("EVRP FS ok", flush=True)
        ok = True
    finally:
        try:
            p.terminate(); p.wait(5)
        except Exception:
            try: p.kill()
            except Exception: pass
        try:
            _, qerr = p.communicate(timeout=2)
            if qerr:
                print("QEMU stderr:", qerr.decode(errors="replace")[-600:], flush=True)
        except Exception:
            pass
        try: srv.close()
        except Exception: pass
    print("LINUX_EVRP_BLK_NET_TEST", "PASS" if ok else "FAIL", flush=True)
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
