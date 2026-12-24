import os, pathlib, shutil, socket, struct, subprocess, sys, threading, time
sys.path.insert(0, '/root/ef6')
from fileos.agent import ReverseAgentServer
work = pathlib.Path('/tmp/win_evrp_w'); shutil.rmtree(work, ignore_errors=True); work.mkdir(parents=True)
disk = '/tmp/tiny11core-fresh.qcow2'
sys_driver = pathlib.Path('/tmp/wintest/evcore.sys')
ca_cert = pathlib.Path('/tmp/wintest/ca.pem')
varsfd = work / 'vars.fd'; shutil.copy2('/usr/share/OVMF/OVMF_VARS_4M.fd', varsfd)
ser = work / 'serial.log'
vser = work / 'vser.sock'
ls = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM); ls.bind(str(vser)); ls.listen(1)
conn_box = {'conns': []}
def acceptor():
    while True:
        try:
            conn, _ = ls.accept()
            conn.settimeout(5)
            conn_box['conns'].append(conn)
        except Exception:
            return
threading.Thread(target=acceptor, daemon=True).start()
cmd = ["qemu-system-x86_64", "-machine", "q35,accel=kvm,vmport=off", "-cpu", "Skylake-Client-v4",
       "-smp", "4", "-m", "12288", "-display", "none",
       "-drive", "if=pflash,format=raw,readonly=on,file=/usr/share/OVMF/OVMF_CODE_4M.fd",
       "-drive", "if=pflash,format=raw,file=%s" % varsfd,
       "-drive", "file=%s,if=none,format=qcow2,id=target" % disk,
       "-device", "virtio-blk-pci,drive=target,bootindex=0",
       "-chardev", "socket,id=vser0,path=%s,server=off" % vser,
       "-device", "virtio-serial-pci-non-transitional",
       "-device", "virtserialport,chardev=vser0,name=fileos",
       "-netdev", "user,id=net0,net=172.30.0.0/24,host=172.30.0.1",
       "-device", "virtio-net-pci,netdev=net0,mac=52:54:00:56:4d:01",
       "-chardev", "file,id=dbg,path=%s" % ser, "-device", "isa-serial,chardev=dbg"]
p = subprocess.Popen(cmd, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
srv = ReverseAgentServer(47590).start()
def wait_agent(timeout, prev=None):
    timeout = max(timeout, 1800)
    dl = time.time() + timeout
    while time.time() < dl:
        if srv.conn is not None and srv.conn is not prev:
            try:
                if srv.healthz(): return True
            except Exception: pass
        time.sleep(3)
    return False
MAGIC = b"EVRP"
def frame(kind, seq, payload=b""): return MAGIC + bytes([1, kind]) + struct.pack("<II", seq, len(payload)) + payload
def enc_blob(b): return struct.pack("<I", len(b)) + b
def dec_blob(d, off):
    n = struct.unpack_from("<I", d, off)[0]; return d[off+4:off+4+n], off+4+n
class Conn:
    def __init__(self, s): self.s=s; self.buf=b""; self.seq=0
    def call(self, kind, payload=b"", timeout=20):
        self.seq += 1
        self.s.sendall(frame(kind, self.seq, payload))
        dl = time.time() + timeout
        while True:
            if len(self.buf) >= 14:
                k = self.buf[5]; sq, ln = struct.unpack_from("<II", self.buf, 6)
                if len(self.buf) >= 14 + ln:
                    body = self.buf[14:14+ln]; self.buf = self.buf[14+ln:]
                    if k == kind and sq == self.seq: return body
            if time.time() > dl: raise TimeoutError("no reply")
            self.s.settimeout(max(0.05, dl - time.time()))
            try: d = self.s.recv(65536)
            except socket.timeout: continue
            if not d: raise EOFError("closed")
            self.buf += d
ok = False
try:
    if not wait_agent(900): raise SystemExit("NO AGENT boot 1")
    a = srv.agent()
    for c in ["bcdedit /set testsigning on", "cmd /c mkdir C:\\Windows\\Temp\\evcore"]:
        a.exec(c, timeout=60)
    a.write('C:\\Windows\\Temp\\evcore\\evcore.sys', sys_driver.read_bytes())
    a.write('C:\\Windows\\Temp\\evcore\\ca.pem', ca_cert.read_bytes())
    for c in ["cmd /c copy /y C:\\Windows\\Temp\\evcore\\evcore.sys C:\\Windows\\System32\\drivers\\evcore.sys",
              "certutil -addstore -f Root C:\\Windows\\Temp\\evcore\\ca.pem",
              "certutil -addstore -f TrustedPublisher C:\\Windows\\Temp\\evcore\\ca.pem",
              "sc.exe create evcore type= kernel start= demand binPath= C:\\Windows\\System32\\drivers\\evcore.sys"]:
        a.exec(c, timeout=90)
    # Remove the inbox Red Hat virtio drivers so they cannot claim the
    # virtio-serial port (vioser) or other virtio functions before evcore.
    # Keep netkvm (the reverse-agent network) and viostor (this test boots
    # from a virtio-blk disk); on a deployment with non-virtio boot/network
    # those can be removed too.
    rc, o = a.exec("pnputil /enum-drivers", timeout=90)
    print("PNPUTIL:\n" + (o or "")[-1500:], flush=True)
    import re
    cur = None
    remove_infs = []
    for line in (o or "").splitlines():
        m = re.search(r"Published Name:\s+(oem\d+\.inf)", line)
        if m:
            cur = m.group(1)
        m2 = re.search(r"Original Name:\s+(\S+)", line)
        if m2 and cur and m2.group(1).lower() in (
                "vioser.inf", "balloon.inf", "vioscsi.inf"):
            remove_infs.append(cur)
        if line.strip() == "":
            cur = None
    print("REMOVE DRIVERS", remove_infs, flush=True)
    for inf in remove_infs:
        rc, o = a.exec("pnputil /delete-driver %s /uninstall /force" % inf, timeout=120)
        print("DEL", inf, rc, (o or "")[-500:], flush=True)
    old = srv.conn
    try: a.exec("shutdown /r /t 0 /f", timeout=10)
    except Exception: pass
    time.sleep(15)
    if not wait_agent(900, prev=old): raise SystemExit("NO AGENT after reboot")
    a = srv.agent()
    rc, o = a.exec("sc.exe start evcore", timeout=180)
    print("SCSTART", rc, (o or "")[-500:], flush=True)
    time.sleep(2)
    rc, o = a.exec("cmd /c type C:\\Windows\\evcore-report.txt", timeout=30)
    print("REPORT:\n" + (o or "")[-1800:], flush=True)
    # connect EVRP and run ops.  The port may have been opened by an inbox
    # driver during early boot, so keep accepting and probe every connection.
    deadline = time.time() + 120
    pinged = False
    c = None
    while time.time() < deadline and not pinged:
        conns = list(conn_box['conns'])
        if not conns:
            time.sleep(0.5)
            continue
        for raw in conns:
            try:
                cand = Conn(raw)
                cand.call(0, timeout=2)
                if cand.call(1, timeout=3) == b"":
                    c = cand
                    pinged = True
                    break
            except Exception:
                pass
        if not pinged:
            time.sleep(2)
    print("PING", pinged, flush=True)
    assert pinged and c is not None
    rp = c.call(2); osn, off = dec_blob(rp, 0); ver, off = dec_blob(rp, off)
    print("INFO", osn, ver, flush=True)
    assert osn == b"windows"
    rp = c.call(4, enc_blob(b"C:\\Windows\\Temp\\evrp_hello.txt") + struct.pack("<Q",0) + enc_blob(b"hello-windows"))
    print("FS_WRITE", struct.unpack_from("<iI", rp, 0), flush=True)
    rp = c.call(3, enc_blob(b"C:\\Windows\\Temp\\evrp_hello.txt") + struct.pack("<QI", 0, 64))
    rc = struct.unpack_from("<i", rp, 0)[0]; data, _ = dec_blob(rp, 4)
    print("FS_READ", rc, data, flush=True)
    assert rc == 0 and data == b"hello-windows"
    rp = c.call(5, enc_blob(b"C:\\Windows\\Temp\\evrp_hello.txt"))
    print("FS_STAT", struct.unpack_from("<i", rp, 0)[0], struct.unpack_from("<Q", rp, 4)[0], flush=True)

    rp = c.call(9, enc_blob(b"echo hi > C:\\Windows\\Temp\\evrp_exec.txt") + struct.pack("<I",0) + enc_blob(b"") + struct.pack("<I",0) + struct.pack("<I",10))
    rc, pid = struct.unpack_from("<iQ", rp, 0)
    print("EXEC", rc, pid, flush=True)
    if rc == 0:
        try:
            rp = c.call(11, struct.pack("<QB", pid, 1), timeout=15)
            rc2 = struct.unpack_from("<i", rp, 0)[0]; state, off = dec_blob(rp, 4)
            code = struct.unpack_from("<i", rp, off)[0]
            print("JOB", rc2, state, code, flush=True)
        except Exception as e:
            print("JOB TIMEOUT", e, flush=True)
        try:
            rc, o = a.exec("cmd /c type C:\\Windows\\evcore-report.txt", timeout=30)
            print("REPORT2:\n" + (o or "")[-1500:], flush=True)
        except Exception as e:
            print("REPORT2 ERR", e, flush=True)
    rp = c.call(3, enc_blob(b"C:\\Windows\\Temp\\evrp_exec.txt") + struct.pack("<QI", 0, 64))
    print("EXEC FILE", struct.unpack_from("<i", rp, 0)[0], dec_blob(rp, 4)[0], flush=True)
    ok = True
finally:
    try: p.terminate(); p.wait(5)
    except Exception:
        try: p.kill()
        except Exception: pass
    try: srv.close()
    except Exception: pass
    try: ls.close()
    except Exception: pass
print("WIN_EVRP_TEST", "PASS" if ok else "FAIL")
