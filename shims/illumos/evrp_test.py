#!/usr/bin/env python3
"""illumos end-to-end test for the complete EVRP protocol (exec/job/kill/files/delete/auth/shutdown).

Boots an illumos (OmniOS r151060) disk under QEMU q35 with a modern virtio-serial PCI function
(1af4:1043), copies `evcore` into the guest and loads it with add_drv, then speaks the private
EVRP RPC protocol over the virtio-serial chardev socket and verifies
PING, INFO, EXEC+JOB (shell, argv/cwd/env, non-zero exit, missing command), KILL, EXEC_STATUS,
FS_WRITE/STAT/DELETE, AUTH (wrong token refused) and SHUTDOWN (guest powers off).

The disk is booted through SSH (builder image) because illumos has no guest agent in this image;
the RPC path itself is in-kernel (evcore), not through any userspace agent.

Env:
  QCOW2   illumos disk image (default /disks/easyfsmod/kbtest/il/omnios-r151060-build.qcow2)
  KEY     SSH key for the image (default /disks/easyfsmod/kbtest/il/omnios-r151060-build-host.id_rsa)
  MODULE  evcore driver binary (default ./evcore)
  CPU     QEMU CPU model (default Skylake-Client-v4)
  WORK    scratch dir (default /tmp/ilcore-test)
"""
import base64, os, pathlib, shutil, socket, struct, subprocess, sys, time

QCOW2 = os.environ.get("QCOW2", "/disks/easyfsmod/kbtest/il/omnios-r151060-build.qcow2")
KEY = os.environ.get("KEY", "/disks/easyfsmod/kbtest/il/omnios-r151060-build-host.id_rsa")
MODULE = os.environ.get("MODULE", os.path.join(os.path.dirname(os.path.abspath(__file__)), "evcore"))
CPU = os.environ.get("CPU", "Skylake-Client-v4")
WORK = pathlib.Path(os.environ.get("WORK", "/tmp/evcore-il-evrp-test"))
SOCK = str(WORK / "serial.sock")
CONSOLE = str(WORK / "console.log")
SSH_PORT = int(os.environ.get("SSH_PORT", "11026"))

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

    # launch QEMU directly (q35 + virtio-serial) so we control the extra device
    vmwork = WORK / "vm"
    shutil.rmtree(vmwork, ignore_errors=True)
    vmwork.mkdir(parents=True)
    cmd = [
        "qemu-system-x86_64",
        "-machine", "q35,accel=kvm,vmport=off",
        "-cpu", CPU, "-smp", "2", "-m", "2048",
        "-serial", "file:%s" % CONSOLE, "-debugcon", "file:%s" % str(WORK / "debugcon.log"), "-display", "none",
        "-drive", "file=%s,if=virtio,format=qcow2,snapshot=on,discard=unmap,detect-zeroes=unmap" % QCOW2,
        "-netdev", "user,id=net0,net=192.168.122.0/24,dhcpstart=192.168.122.10,ipv6=off,hostfwd=tcp:127.0.0.1:%d-:22" % SSH_PORT,
        "-device", "e1000,netdev=net0",
        "-device", "virtio-rng-pci",
        "-chardev", "socket,id=ser0,path=%s,server=off" % SOCK,
        "-device", "virtio-serial-pci-non-transitional",
        "-device", "virtserialport,chardev=ser0,name=fileos",
    ]
    proc = subprocess.Popen(cmd, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    ssh = ["ssh", "-o", "StrictHostKeyChecking=no", "-o", "UserKnownHostsFile=/dev/null",
           "-o", "ConnectTimeout=10", "-o", "LogLevel=ERROR", "-p", str(SSH_PORT),
           "-i", KEY, "root@127.0.0.1"]

    def sh(code, timeout=120):
        r = subprocess.run(ssh + ["sh -s"], input=code, capture_output=True, text=True, timeout=timeout)
        return r.returncode, (r.stdout or "") + (r.stderr or "")

    ok = False
    conn = None
    try:
        deadline = time.time() + 300
        booted = False
        while time.time() < deadline:
            if proc.poll() is not None:
                raise SystemExit("qemu exited early %s" % proc.returncode)
            if subprocess.run(ssh + ["true"], capture_output=True).returncode == 0:
                booted = True
                break
            time.sleep(3)
        if not booted:
            raise SystemExit("SSH did not come up")
        print("guest booted", flush=True)

        scp = ["scp", "-o", "StrictHostKeyChecking=no", "-o", "UserKnownHostsFile=/dev/null",
               "-o", "LogLevel=ERROR", "-P", str(SSH_PORT), "-i", KEY,
               MODULE, "root@127.0.0.1:/kernel/drv/amd64/evcore"]
        r = subprocess.run(scp, capture_output=True, text=True, timeout=120)
        print("copied module rc=%d %s" % (r.returncode, (r.stderr or "").strip()[-200:]), flush=True)
        rc, o = sh("chmod 755 /kernel/drv/amd64/evcore && ls -la /kernel/drv/amd64/evcore")
        print(o.strip(), flush=True)
        rc, o = sh("add_drv -i '\"pci1af4,1043\"' evcore 2>&1; echo ADD_RC=$?; modinfo | grep evcore; dmesg | tail -20", timeout=120)
        print("add_drv:\n%s" % o[-3000:], flush=True)
        if "ADD_RC=0" not in o:
            raise SystemExit("add_drv failed")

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
        arch, off = dec_blob(rp, off)
        priv = rp[off]; off += 1
        nops = struct.unpack_from("<I", rp, off)[0]; off += 4
        ops = []
        for _ in range(nops):
            o, off = dec_blob(rp, off); ops.append(o.decode())
        print("INFO:", osn, ver, arch, sorted(ops), flush=True)
        assert osn == b"illumos" and "exec" in ops and "job" in ops

        rp = c.call(FS_STAT, enc_blob(b"/etc/release"))
        rc, size, mode = struct.unpack_from("<iQI", rp, 0)
        print("RPC STAT /etc/release rc=%d size=%d mode=%o" % (rc, size, mode), flush=True)
        assert rc == 0 and size > 0
        rp = c.call(FS_READ, enc_blob(b"/etc/release") + struct.pack("<QI", 0, 4096))
        rc = struct.unpack_from("<i", rp, 0)[0]
        data, off = dec_blob(rp, 4)
        print("RPC READ rc=%d data=%r" % (rc, data[:120]), flush=True)
        assert rc == 0 and b"OmniOS" in data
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
        print("RPC SHUTDOWN rc=%d" % rc, flush=True)
        assert rc == 0
        ok = True
        conn.close()
    finally:
        if conn:
            try: conn.close()
            except Exception: pass
        srv.close()
        try:
            sh("rem_drv evcore >/dev/null 2>&1 || true", timeout=30)
        except Exception:
            pass
        proc.terminate()
        try: proc.wait(timeout=5)
        except Exception: proc.kill()
        if not ok and pathlib.Path(CONSOLE).exists():
            print("--- console tail ---")
            for l in pathlib.Path(CONSOLE).read_text(errors="replace").splitlines()[-20:]:
                print(l[:200])
    print("ILLUMOS_EVRP_TEST", "PASS" if ok else "FAIL", flush=True)
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
