#!/usr/bin/env python3
"""Real macOS 14 end-to-end test for the EVRP RPC server in evcore.kext.

Boots the macOS 14 disk with an OpenCore ESP whose Kernel/Add contains evcore.kext
and a non-transitional virtio-serial device (1af4:1043) with a named port "fileos".
The kext serves EVRP directly on that port (no guest userspace agent):

  PING / INFO, FS_WRITE / FS_READ / FS_STAT / FS_LIST / FS_DELETE,
  EXEC (shell + argv/cwd) / JOB / EXEC_STATUS / KILL.

Environment (defaults point at kvmfs paths):
  EVCORE_BOOT_IMG   OpenCore ESP image with evcore.kext (default /tmp/boot-evcore-evrp.img)
  EVCORE_MAC_DISK   macOS 14 raw disk  (default /disks/work/repo-disks/macos-14-ehyp.raw)
  EVCORE_MAC_ROM    macos.rom          (default /disks/work/macfw/macos.rom)
  EVCORE_MAC_VARS   macos.vars         (default /disks/work/macfw/macos.vars)
"""
import os, pathlib, shutil, socket, subprocess, sys, struct, time

work = pathlib.Path(os.environ.get("EVCORE_WORK", "/tmp/mac_evrp_w"))
shutil.rmtree(work, ignore_errors=True); work.mkdir(parents=True)
boot = os.environ.get("EVCORE_BOOT_IMG", "/tmp/boot-evcore-evrp.img")
disk = os.environ.get("EVCORE_MAC_DISK", "/disks/work/repo-disks/macos-14-ehyp.raw")
rom = os.environ.get("EVCORE_MAC_ROM", "/disks/work/macfw/macos.rom")
vars_in = os.environ.get("EVCORE_MAC_VARS", "/disks/work/macfw/macos.vars")
ser = work / "serial.log"
shutil.copy2(vars_in, work / "vars.fd")
evsock = str(work / "evrp.sock")
ls = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM); ls.bind(evsock); ls.listen(1)

MAGIC = b"EVRP"
PING, INFO, FS_READ, FS_WRITE, FS_STAT, FS_LIST, SHUTDOWN = 1, 2, 3, 4, 5, 6, 7
FS_DELETE, EXEC, EXEC_STATUS, JOB, KILL, AUTH = 8, 9, 10, 11, 12, 13


def enc_blob(b): return struct.pack("<I", len(b)) + b
def dec_blob(d, off):
    n = struct.unpack_from("<I", d, off)[0]
    return d[off + 4:off + 4 + n], off + 4 + n
def enc_exec(shell="", argv=(), cwd="", env=(), timeout=0):
    b = enc_blob(shell.encode()) + struct.pack("<I", len(argv))
    for a in argv: b += enc_blob(a.encode())
    b += enc_blob(cwd.encode()) + struct.pack("<I", len(env))
    for e in env: b += enc_blob(e.encode())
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
    def __init__(self, s): self.s = s; self.buf = b""; self.seq = 0
    def call(self, kind, payload=b"", timeout=20):
        self.seq += 1
        self.s.sendall(MAGIC + bytes([1, kind]) + struct.pack("<II", self.seq, len(payload)) + payload)
        dl = time.time() + timeout
        while True:
            if len(self.buf) >= 14:
                k = self.buf[5]; sq, ln = struct.unpack_from("<II", self.buf, 6)
                if len(self.buf) >= 14 + ln:
                    body = self.buf[14:14 + ln]; self.buf = self.buf[14 + ln:]
                    if k == kind and sq == self.seq: return body
            if time.time() > dl: raise TimeoutError("no reply")
            self.s.settimeout(max(0.05, dl - time.time()))
            try: d = self.s.recv(65536)
            except socket.timeout: continue
            if not d: raise EOFError("closed")
            self.buf += d


CPU = ("Skylake-Client-v4,vendor=GenuineIntel,vmx=off,vmware-cpuid-freq=on,-pdpe1gb,"
       "+invtsc,+ssse3,+sse4.2,+popcnt,+avx,+avx2,+aes,+fma,+bmi1,+bmi2,+smep,+xsave,"
       "+xsaveopt,+xgetbv1,+movbe,+rdrand,check")
cmd = ["qemu-system-x86_64", "-machine", "q35,accel=kvm,vmport=off", "-m", "12288",
       "-cpu", CPU, "-smp", "4,sockets=1,dies=1,cores=4,threads=1",
       "-drive", "if=pflash,format=raw,readonly=on,file=%s" % rom,
       "-drive", "if=pflash,format=raw,file=%s" % (work / 'vars.fd'),
       "-chardev", "socket,id=ser0,path=%s,server=off" % evsock,
       "-device", "virtio-serial-pci-non-transitional",
       "-device", "virtserialport,chardev=ser0,name=fileos",
       "-drive", "file=%s,format=raw,if=none,id=oc" % boot,
       "-device", "virtio-blk-pci,drive=oc,bootindex=0",
       "-drive", "file=%s,if=none,format=raw,id=target" % disk,
       "-device", "virtio-blk-pci,drive=target,bootindex=1",
       "-netdev", "user,id=net0,net=172.30.0.0/24,host=172.30.0.1",
       "-device", "virtio-net-pci,netdev=net0,mac=52:54:00:56:4d:01",
       "-chardev", "file,id=dbg,path=%s" % ser, "-device", "isa-serial,chardev=dbg",
       "-global", "ICH9-LPC.disable_s3=1", "-global", "ICH9-LPC.disable_s4=1",
       "-display", "none"]
p = subprocess.Popen(cmd, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
ok = False
try:
    ls.settimeout(float(os.environ.get("EVRP_ACCEPT", "150")))
    conn, _ = ls.accept(); conn.settimeout(10)
    c = Conn(conn)
    # Wait for the kext to report the RPC server is running: QEMU drops data written
    # to a virtio-serial port before the guest opens it.
    dl = time.time() + 150
    while time.time() < dl:
        try: txt = ser.read_text(errors="replace")
        except Exception: txt = ""
        if "rpc server running" in txt: break
        time.sleep(1)
    time.sleep(2)
    assert c.call(PING, timeout=10) == b""
    print("PING ok", flush=True)
    rp = c.call(INFO, timeout=10)
    osn, off = dec_blob(rp, 0); ver, off = dec_blob(rp, off); arch, off = dec_blob(rp, off)
    priv = rp[off]; off += 1; nops = struct.unpack_from("<I", rp, off)[0]; off += 4
    ops = []
    for _ in range(nops):
        o, off = dec_blob(rp, off); ops.append(o.decode())
    print("INFO", osn, ver, arch, sorted(ops), flush=True)
    assert osn == b"darwin"
    rp = c.call(FS_WRITE, enc_blob(b"/tmp/evrp_hello.txt") + struct.pack("<Q", 0) + enc_blob(b"hello-darwin"))
    assert struct.unpack_from("<iI", rp, 0) == (0, 12)
    rp = c.call(FS_READ, enc_blob(b"/tmp/evrp_hello.txt") + struct.pack("<QI", 0, 64))
    rc = struct.unpack_from("<i", rp, 0)[0]; data, _ = dec_blob(rp, 4)
    print("FS_WRITE/READ", rc, data, flush=True)
    assert rc == 0 and data == b"hello-darwin"
    rp = c.call(FS_STAT, enc_blob(b"/tmp/evrp_hello.txt"))
    assert struct.unpack_from("<i", rp, 0)[0] == 0 and struct.unpack_from("<Q", rp, 4)[0] == 12
    rp = c.call(FS_LIST, enc_blob(b"/tmp"))
    rc = struct.unpack_from("<i", rp, 0)[0]; blob, _ = dec_blob(rp, 4)
    cnt = struct.unpack_from("<I", blob, 0)[0]; off = 4; names = []
    for _ in range(cnt):
        n = struct.unpack_from("<I", blob, off)[0]; off += 4
        names.append(blob[off:off + n].decode()); off += n
    print("FS_LIST", len(names), "evrp_hello.txt" in names, flush=True)
    assert rc == 0 and "evrp_hello.txt" in names
    rp = c.call(EXEC, enc_exec(shell="echo hello-$((1+2)); echo err >&2; exit 3", timeout=10))
    rc, pid = struct.unpack_from("<iQ", rp, 0)
    assert rc == 0 and pid > 0
    rp = c.call(JOB, struct.pack("<QB", pid, 1), timeout=30)
    rc, state, code, out, err = dec_job(rp)
    print("JOB shell", state, code, out, err, flush=True)
    assert state == "exited" and code == 3 and out.strip() == b"hello-3" and b"err" in err
    rp = c.call(EXEC, enc_exec(argv=["/bin/sh", "-c", "pwd; echo V=$MYVAR"], cwd="/tmp", env=["MYVAR=xyz"], timeout=10))
    rc, pid = struct.unpack_from("<iQ", rp, 0); assert rc == 0
    rp = c.call(JOB, struct.pack("<QB", pid, 1), timeout=30)
    rc, state, code, out, err = dec_job(rp)
    print("JOB argv/cwd", state, code, out, flush=True)
    assert code == 0 and b"/tmp" in out and b"V=xyz" in out
    rp = c.call(EXEC, enc_exec(shell="sleep 30", timeout=60))
    rc, pid = struct.unpack_from("<iQ", rp, 0); assert rc == 0
    time.sleep(1)
    rp = c.call(EXEC_STATUS, struct.pack("<Q", pid))
    rc = struct.unpack_from("<i", rp, 0)[0]
    rp = c.call(KILL, struct.pack("<Q", pid))
    print("KILL", struct.unpack_from("<i", rp, 0)[0], flush=True)
    rp = c.call(JOB, struct.pack("<QB", pid, 1), timeout=20)
    rc, state, code, out, err = dec_job(rp)
    print("JOB killed", state, code, flush=True)
    assert state == "exited" and code != 0
    rp = c.call(FS_DELETE, enc_blob(b"/tmp/evrp_hello.txt") + b"\x00")
    rc = struct.unpack_from("<i", rp, 0)[0]
    rp = c.call(FS_STAT, enc_blob(b"/tmp/evrp_hello.txt"))
    st = struct.unpack_from("<i", rp, 0)[0]
    print("FS_DELETE", rc, "stat-after", st, flush=True)
    assert rc == 0 and st < 0
    ok = True
finally:
    try: p.kill()
    except Exception: pass
    try: ls.close()
    except Exception: pass
print("MAC_EVRP_TEST", "PASS" if ok else "FAIL")
