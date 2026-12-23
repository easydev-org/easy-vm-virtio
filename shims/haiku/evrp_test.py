import os, pathlib, shutil, socket, subprocess, sys, struct, time
sys.path.insert(0, "/root/ef6")
from fileos.agent import ReverseAgentServer

WORK = pathlib.Path("/tmp/haiku_evrp_w")
RPC_PORT = 47590
IMAGE = "/tmp/haiku_new.raw.zst"
EVCORE = "/tmp/haiku_evcore_new"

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
        self.s = sock; self.buf = b""; self.seq = 0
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
    def call(self, kind, payload=b"", timeout=30):
        self.seq += 1
        self.s.sendall(enc_frame(kind, self.seq, payload))
        rk, rs, rp = self.recv_frame(timeout)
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
    rc = struct.unpack_from("<i", rp, 0)[0]; off = 4
    state, off = dec_blob(rp, off)
    code = struct.unpack_from("<i", rp, off)[0]; off += 4
    out, off = dec_blob(rp, off)
    err, off = dec_blob(rp, off)
    return rc, state.decode(), code, out, err


def main():
    shutil.rmtree(WORK, ignore_errors=True); WORK.mkdir(parents=True)
    disk = WORK / "disk.raw"
    subprocess.run(["zstd", "-d", "-q", "-f", IMAGE, "-o", str(disk)], check=True)
    srv = ReverseAgentServer(RPC_PORT).start()
    evrp_sock = str(WORK / "evrp.sock")
    ls = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM); ls.bind(evrp_sock); ls.listen(1)
    p = None
    def run(extra, tag, timeout=220):
        nonlocal p
        qmp = str(WORK / ("qmp_%s.sock" % tag))
        cmd = ["qemu-system-x86_64", "-machine", "q35,accel=kvm,vmport=off", "-cpu", "Skylake-Client-v4",
               "-smp", "2", "-m", "2048", "-display", "none",
               "-serial", "file:%s" % (WORK / ("serial_%s.log" % tag)),
               "-qmp", "unix:%s,server=on,wait=off" % qmp,
               "-drive", "file=%s,if=none,format=raw,id=target" % disk,
               "-device", "ide-hd,drive=target,bus=ide.0,bootindex=0",
               "-netdev", "user,id=agentnet", "-device", "e1000,netdev=agentnet"] + extra
        p = subprocess.Popen(cmd, stdout=subprocess.DEVNULL, stderr=open(WORK / ("err_%s" % tag), "w"))
        for _ in range(150):
            if os.path.exists(qmp): break
            time.sleep(0.1)
        q = socket.socket(socket.AF_UNIX); q.connect(qmp); qf = q.makefile("rwb")
        qf.readline(); qf.write(b'{"execute":"qmp_capabilities"}\n'); qf.flush(); qf.readline()
        deadline = time.time() + timeout; sent = 0; last = 0
        while time.time() < deadline:
            if srv.conn is not None and srv.healthz(): return True
            if sent < 30 and time.time() - last > 1.0:
                try:
                    qf.write(b'{"execute":"send-key","arguments":{"keys":[{"type":"qcode","data":"ret"}]}}\n'); qf.flush(); qf.readline()
                except Exception: pass
                sent += 1; last = time.time()
            time.sleep(0.5)
        return False
    ok = False
    try:
        if not run([], "boot1"): raise SystemExit("no agent boot1")
        a = srv.agent()
        a.write("/boot/system/add-ons/kernel/drivers/bin/evcore", pathlib.Path(EVCORE).read_bytes())
        a.exec("chmod 755 /boot/system/add-ons/kernel/drivers/bin/evcore; rm -f /boot/system/add-ons/kernel/boot/virtio_scsi.disabled /boot/system/add-ons/kernel/busses/scsi/virtio_scsi.disabled; sync", timeout=30)
        try: p.kill()
        except Exception: pass
        time.sleep(3); srv.conn = None; srv._agent = None
        if not run([
            "-chardev", "socket,id=ser0,path=%s,server=off" % evrp_sock,
            "-device", "virtio-serial-pci-non-transitional",
            "-device", "virtserialport,chardev=ser0,name=fileos",
        ], "boot2", timeout=260): raise SystemExit("no agent boot2")
        a = srv.agent()
        rc, o = a.exec("cat /dev/evcore | tail -6", timeout=30)
        print("EVCORE REPORT:\n" + (o or "")[-1200:], flush=True)
        # wait for host end of the virtio-serial port
        ls.settimeout(30)
        conn, _ = ls.accept(); conn.settimeout(15)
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
        assert osn == b"haiku"
        # FS_WRITE / FS_READ / FS_STAT / FS_LIST
        rp = c.call(FS_WRITE, enc_blob(b"/tmp/evrp_hello.txt") + struct.pack("<Q", 0) + enc_blob(b"hello-haiku"))
        rc, w = struct.unpack_from("<iI", rp, 0)
        print("FS_WRITE", rc, w, flush=True)
        assert rc == 0 and w == 11
        rp = c.call(FS_READ, enc_blob(b"/tmp/evrp_hello.txt") + struct.pack("<QI", 0, 64))
        rc = struct.unpack_from("<i", rp, 0)[0]; data, _ = dec_blob(rp, 4)
        print("FS_READ", rc, data, flush=True)
        assert rc == 0 and data == b"hello-haiku"
        rp = c.call(FS_STAT, enc_blob(b"/tmp/evrp_hello.txt"))
        rc = struct.unpack_from("<i", rp, 0)[0]
        size = struct.unpack_from("<Q", rp, 4)[0]
        print("FS_STAT", rc, size, flush=True)
        assert rc == 0 and size == 11
        rp = c.call(FS_LIST, enc_blob(b"/tmp"))
        rc = struct.unpack_from("<i", rp, 0)[0]; blob, _ = dec_blob(rp, 4)
        cnt = struct.unpack_from("<I", blob, 0)[0] if len(blob) >= 4 else 0
        names = []
        off = 4
        for _ in range(cnt):
            n = struct.unpack_from("<I", blob, off)[0]; off += 4
            names.append(blob[off:off+n].decode()); off += n
        print("FS_LIST /tmp:", rc, len(names), "evrp_hello.txt" in names, flush=True)
        assert rc == 0 and "evrp_hello.txt" in names
        # EXEC shell
        rp = c.call(EXEC, enc_exec(shell="echo hello-3", timeout=10))
        rc, pid = struct.unpack_from("<iQ", rp, 0)
        print("EXEC", rc, pid, flush=True)
        assert rc == 0 and pid > 0
        rp = c.call(JOB, struct.pack("<QB", pid, 1), timeout=30)
        rc, state, code, out, err = dec_job(rp)
        print("JOB:", rc, state, code, out, err, flush=True)
        assert rc == 0 and state == "exited" and out.strip() == b"hello-3"
        # EXEC argv + cwd
        rp = c.call(EXEC, enc_exec(argv=["/bin/sh", "-c", "pwd"], cwd="/tmp", timeout=10))
        rc, pid = struct.unpack_from("<iQ", rp, 0); assert rc == 0
        rp = c.call(JOB, struct.pack("<QB", pid, 1), timeout=30)
        rc, state, code, out, err = dec_job(rp)
        print("JOB argv/cwd:", state, code, out, err, flush=True)
        assert b"/tmp" in out
        # FS_DELETE
        rp = c.call(FS_DELETE, enc_blob(b"/tmp/evrp_hello.txt") + b"\x00")
        rc = struct.unpack_from("<i", rp, 0)[0]
        print("FS_DELETE", rc, flush=True)
        assert rc == 0
        ok = True
    finally:
        try: p.kill()
        except Exception: pass
        try: ls.close()
        except Exception: pass
        try: srv.close()
        except Exception: pass
    print("HAIKU_EVRP_TEST", "PASS" if ok else "FAIL")


if __name__ == "__main__":
    main()
