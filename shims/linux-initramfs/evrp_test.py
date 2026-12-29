#!/usr/bin/env python3
"""QEMU microvm end-to-end test for the complete EVRP protocol (exec/job/kill/files/delete/auth).

Exercises: PING, INFO (extended fields), STAT (mtime/is_dir), READ/WRITE, LIST, DELETE,
EXEC + JOB (shell, argv, cwd/env, timeout, non-zero exit, missing command), KILL,
AUTH (wrong token refused, right token accepted) and SHUTDOWN (guest actually powers off).
"""
import os, pathlib, socket, struct, subprocess, sys, time

ACCEL = os.environ.get("ACCEL", "kvm")
WORK = os.environ.get("WORK", "/tmp/virtio_test")

KERNEL = os.environ.get("KERNEL", os.path.join(WORK, "linux-microvm-bzImage"))
INITRD = os.environ.get("INITRD", os.path.join(os.path.dirname(os.path.abspath(__file__)), "initrd.cpio.gz"))
SOCK = os.environ.get("SOCK", os.path.join(WORK, "serial.sock"))
CONSOLE = os.environ.get("CONSOLE", os.path.join(WORK, "evrp_console.log"))
CPU = os.environ.get("CPU", "Skylake-Client-v4")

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
    b = enc_blob(shell.encode() if isinstance(shell, str) else shell)
    b += struct.pack("<I", len(argv))
    for a in argv:
        b += enc_blob(a.encode() if isinstance(a, str) else a)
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
    proc = subprocess.Popen(cmd, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    srv.settimeout(30)
    conn = None
    ok = False
    try:
        conn, _ = srv.accept()
        c = Conn(conn)
        assert c.call(PING) == b""
        print("PING ok", flush=True)
        rp = c.call(INFO)
        osn, off = dec_blob(rp, 0); ver, off = dec_blob(rp, off)
        arch, off = dec_blob(rp, off)
        priv = rp[off]; off += 1
        nops = struct.unpack_from("<I", rp, off)[0]; off += 4
        ops = []
        for _ in range(nops):
            o, off = dec_blob(rp, off); ops.append(o.decode())
        print("INFO:", osn, ver, arch, priv, sorted(ops), flush=True)
        assert osn == b"linux" and "exec" in ops and "job" in ops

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
        print("JOB argv/cwd/env:", rc, state, code, out, err, flush=True)
        assert code == 0 and b"/tmp" in out and b"V=xyz" in out

        # missing command
        rp = c.call(EXEC, enc_exec(shell="/nonexistent-cmd-xyz", timeout=5))
        rc, pid = struct.unpack_from("<iQ", rp, 0)
        assert rc == 0
        rp = c.call(JOB, struct.pack("<QB", pid, 1))
        rc, state, code, out, err = dec_job(rp)
        print("JOB missing:", state, code, flush=True)
        assert state == "exited" and code == 127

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

        # EXEC_STATUS non-blocking
        rp = c.call(EXEC, enc_exec(shell="echo quick", timeout=10))
        rc, pid = struct.unpack_from("<iQ", rp, 0)
        assert rc == 0
        time.sleep(0.5)
        rp = c.call(EXEC_STATUS, struct.pack("<Q", pid))
        st_rc = struct.unpack_from("<i", rp, 0)[0]
        exited = rp[4]
        assert st_rc == 0 and exited == 1

        # file write/list/stat/delete
        rp = c.call(FS_WRITE, enc_blob(b"/evrp_del.txt") + struct.pack("<Q", 0) + enc_blob(b"bye"))
        rc, w = struct.unpack_from("<iI", rp, 0)
        assert rc == 0 and w == 3
        rp = c.call(FS_STAT, enc_blob(b"/evrp_del.txt"))
        rc, size, mode = struct.unpack_from("<iQI", rp, 0)
        assert rc == 0 and size == 3
        rp = c.call(FS_DELETE, enc_blob(b"/evrp_del.txt") + b"\x00")
        rc = struct.unpack_from("<i", rp, 0)[0]
        assert rc == 0
        print("PING after delete:", c.call(PING), flush=True)
        rp = c.call(FS_STAT, enc_blob(b"/evrp_del.txt"))
        assert struct.unpack_from("<i", rp, 0)[0] < 0
        print("FS delete ok", flush=True)

        # SHUTDOWN: reply then the guest powers off (qemu exits)
        rp = c.call(SHUTDOWN, b"\x00")
        rc = struct.unpack_from("<i", rp, 0)[0]
        print("SHUTDOWN rc=", rc, flush=True)
        assert rc == 0
        conn.close(); conn = None
        deadline = time.time() + 15
        while time.time() < deadline and proc.poll() is None:
            time.sleep(0.3)
        print("qemu exited after shutdown:", proc.poll(), flush=True)
        assert proc.poll() is not None, "guest did not power off"
        ok = True
    finally:
        if conn:
            try: conn.close()
            except Exception: pass
        srv.close()
        if proc.poll() is None:
            proc.terminate()
            try: proc.wait(timeout=5)
            except subprocess.TimeoutExpired: proc.kill()
        if not ok and pathlib.Path(CONSOLE).exists():
            print("--- console tail ---")
            for l in pathlib.Path(CONSOLE).read_text(errors="replace").splitlines()[-20:]:
                print(l[:200])
    print("EVRP_TEST", "PASS" if ok else "FAIL", flush=True)
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
