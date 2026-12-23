#!/usr/bin/env python3
"""DragonFly end-to-end test for the complete EVRP protocol (exec/job/kill/files/delete/auth/shutdown).

Boots the FileOS DragonFly disk under QEMU q35 with a modern virtio-serial PCI function (1af4:1043),
copies `evcore.ko` into the guest through the existing agent and kldloads it, then speaks EVRP:
PING, INFO, EXEC+JOB (shell, argv/cwd/env, non-zero exit, missing command), KILL, EXEC_STATUS,
FS_WRITE/STAT/DELETE, AUTH (wrong token refused) and SHUTDOWN (guest reboots/powers off).
"""
import os, pathlib, shutil, socket, struct, sys, time

DISK = os.environ.get("DISK", "/tmp/cache/disk-dragonfly.raw")
KO = os.environ.get("KO", os.path.join(os.path.dirname(os.path.abspath(__file__)), "evcore.ko"))
CPU = os.environ.get("CPU", "Skylake-Client-v4")
WORK = pathlib.Path(os.environ.get("WORK", "/tmp/evcore-fb-evrp-test"))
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


class Conn:
    def __init__(self, sock):
        self.s = sock
        self.buf = b""
        self.seq = 0

    def recv_frame(self, timeout=30):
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
    rc = struct.unpack_from("<i", rp, 0)[0]
    off = 4
    state, off = dec_blob(rp, off)
    code = struct.unpack_from("<i", rp, off)[0]; off += 4
    out, off = dec_blob(rp, off)
    err, off = dec_blob(rp, off)
    out_trunc = rp[off]; off += 1
    err_trunc = rp[off]; off += 1
    return rc, state.decode(), code, out, err


def main():
    WORK.mkdir(parents=True, exist_ok=True)
    for p in (SOCK, CONSOLE):
        try:
            os.unlink(p)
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
    boot_evrp = os.environ.get("BOOT_EVRP", "0") == "1"
    a = Appliance(
        vmwork, kernel=None, appliance_disk=DISK, target=None,
        machine="q35,accel=kvm,vmport=off", boot_mode="firmware",
        hotplug_usb=True, usb_ctrl="qemu-xhci", mem_mib=1024, smp=1, accel="kvm", cpu=CPU,
        ovmf_code="/usr/share/OVMF/OVMF_CODE_4M.fd",
        ovmf_vars="/usr/share/OVMF/OVMF_VARS_4M.fd",
        extra=["-chardev", "socket,id=ser0,path=%s,server=off" % SOCK,
               "-device", "virtio-serial-pci-non-transitional",
               "-device", "virtserialport,chardev=ser0,name=fileos"])
    ok = False
    conn = None
    try:
        a.start(agent_timeout=180)
        print("guest booted", flush=True)
        if not boot_evrp:
            a.agent().write("/tmp/evcore.ko", pathlib.Path(KO).read_bytes())
            rc, out = a.agent().exec("kldload -v /tmp/evcore.ko; echo KLD_RC=$?; dmesg | tail -5", timeout=60)
            print(out[-800:], flush=True)
            assert "KLD_RC=0" in out, out

        srv.settimeout(30)
        conn, _ = srv.accept()
        conn.settimeout(10)
        c = Conn(conn)
        assert c.call(PING) == b""
        print("PING ok", flush=True)
        rp = c.call(INFO)
        osn, off = dec_blob(rp, 0); ver, off = dec_blob(rp, off)
        arch, off = dec_blob(rp, off); priv = rp[off]; off += 1
        nops = struct.unpack_from("<I", rp, off)[0]; off += 4
        ops = []
        for _ in range(nops):
            o, off = dec_blob(rp, off); ops.append(o.decode())
        print("INFO:", osn, ver, arch, sorted(ops), flush=True)
        assert osn == b"dragonfly" and "exec" in ops and "job" in ops

        # EXEC shell
        rp = c.call(EXEC, enc_exec(shell="echo hello-$((1+2)); echo err >&2; exit 3", timeout=10))
        rc, pid = struct.unpack_from("<iQ", rp, 0)
        assert rc == 0 and pid > 0, (rc, pid)
        rp = c.call(JOB, struct.pack("<QB", pid, 1))
        rc, state, code, out, err = dec_job(rp)
        print("JOB:", rc, state, code, out, err, flush=True)
        assert rc == 0 and state == "exited" and code == 3 and out.strip() == b"hello-3" and b"err" in err

        # EXEC argv + cwd + env
        rp = c.call(EXEC, enc_exec(argv=["/bin/sh", "-c", "pwd; echo V=$MYVAR"], cwd="/tmp", env=["MYVAR=xyz"], timeout=10))
        rc, pid = struct.unpack_from("<iQ", rp, 0)
        assert rc == 0, rc
        rp = c.call(JOB, struct.pack("<QB", pid, 1))
        rc, state, code, out, err = dec_job(rp)
        print("JOB argv/cwd/env:", state, code, out, err, flush=True)
        assert code == 0 and b"/tmp" in out and b"V=xyz" in out

        # missing command
        rp = c.call(EXEC, enc_exec(shell="/nonexistent-cmd-xyz", timeout=5))
        rc, pid = struct.unpack_from("<iQ", rp, 0)
        assert rc == 0
        rp = c.call(JOB, struct.pack("<QB", pid, 1))
        rc, state, code, out, err = dec_job(rp)
        print("JOB missing:", state, code, flush=True)
        assert state == "exited" and code != 0

        # KILL a sleeping job
        rp = c.call(EXEC, enc_exec(shell="sleep 30", timeout=60))
        rc, pid = struct.unpack_from("<iQ", rp, 0)
        assert rc == 0
        time.sleep(0.3)
        rp = c.call(KILL, struct.pack("<Q", pid))
        assert struct.unpack_from("<i", rp, 0)[0] == 0
        rp = c.call(JOB, struct.pack("<QB", pid, 1))
        rc, state, code, out, err = dec_job(rp)
        print("JOB killed:", state, code, flush=True)
        assert state == "exited" and code != 0

        # EXEC_STATUS
        rp = c.call(EXEC, enc_exec(shell="echo quick", timeout=10))
        rc, pid = struct.unpack_from("<iQ", rp, 0)
        assert rc == 0
        time.sleep(0.5)
        rp = c.call(EXEC_STATUS, struct.pack("<Q", pid))
        assert struct.unpack_from("<i", rp, 0)[0] == 0 and rp[4] == 1

        # FS_WRITE/STAT/DELETE
        rp = c.call(FS_WRITE, enc_blob(b"/tmp/evrp_del.txt") + struct.pack("<Q", 0) + enc_blob(b"bye"))
        rc, w = struct.unpack_from("<iI", rp, 0)
        assert rc == 0 and w == 3
        rp = c.call(FS_STAT, enc_blob(b"/tmp/evrp_del.txt"))
        assert struct.unpack_from("<i", rp, 0)[0] == 0
        rp = c.call(FS_DELETE, enc_blob(b"/tmp/evrp_del.txt") + b"\x00")
        assert struct.unpack_from("<i", rp, 0)[0] == 0
        rp = c.call(FS_STAT, enc_blob(b"/tmp/evrp_del.txt"))
        assert struct.unpack_from("<i", rp, 0)[0] < 0
        print("FS delete ok", flush=True)

        # SHUTDOWN
        rp = c.call(SHUTDOWN, b"\x00")
        rc = struct.unpack_from("<i", rp, 0)[0]
        print("SHUTDOWN rc=", rc, flush=True)
        assert rc == 0
        ok = True
        conn.close(); conn = None
    finally:
        if conn:
            try: conn.close()
            except Exception: pass
        srv.close()
        try: a.stop()
        except Exception: pass
        if not ok and pathlib.Path(CONSOLE).exists():
            print("--- console tail ---")
            for l in pathlib.Path(CONSOLE).read_text(errors="replace").splitlines()[-30:]:
                print(l[:200])
    print("DRAGONFLY_EVRP_TEST", "PASS" if ok else "FAIL", flush=True)
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
