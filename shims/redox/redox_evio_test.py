import functools, http.server, json, os, pathlib, shutil, socket, subprocess, sys, threading, time
work = pathlib.Path("/tmp/redox_evio_w"); shutil.rmtree(work, ignore_errors=True); work.mkdir(parents=True)
disk = work / "disk.img"
shutil.copyfile("/tmp/redox_fresh.img", disk)
shutil.copy2("/usr/share/OVMF/OVMF_VARS_4M.fd", work / "vars.fd")
qmp = str(work / "qmp.sock")
srvdir = pathlib.Path("/tmp/latest_http"); srvdir.mkdir(exist_ok=True)
shutil.copyfile("/tmp/evcore_redox09_new", srvdir / "evcore")
results = {}; lock = threading.Lock()
class Handler(http.server.SimpleHTTPRequestHandler):
    def __init__(self, *a, **kw): super().__init__(*a, directory=str(srvdir), **kw)
    def log_message(self, *a): pass
    def do_POST(self):
        n = int(self.headers.get("Content-Length", "0")); body = self.rfile.read(n)
        with lock: results[self.path] = body
        self.send_response(200); self.send_header("Content-Length", "2"); self.end_headers(); self.wfile.write(b"ok")
httpd = http.server.ThreadingHTTPServer(("127.0.0.1", 18080), Handler)
threading.Thread(target=httpd.serve_forever, daemon=True).start()
(srvdir / "t.sh").write_text("""#!/bin/sh
exec >/tmp/og 2>&1
/tmp/e selftest evio; /tmp/e selftest evioshm
echo RC=$?
cat /tmp/evcore.log 2>&1
curl -sS --data-binary @/tmp/og http://10.0.2.2:18080/res_evio
""")
cmd = ["qemu-system-x86_64", "-machine", "q35,accel=kvm,vmport=off", "-cpu", "Skylake-Client-v4",
       "-smp", "2", "-m", "2048", "-display", "none", "-qmp", "unix:%s,server=on,wait=off" % qmp,
       "-drive", "if=pflash,format=raw,readonly=on,file=/usr/share/OVMF/OVMF_CODE_4M.fd",
       "-drive", "if=pflash,format=raw,file=%s" % (work / "vars.fd"),
       "-drive", "file=%s,if=none,format=raw,id=d" % disk, "-device", "virtio-blk-pci,drive=d",
       "-device", "virtio-gpu-pci,disable-legacy=on",
       "-netdev", "user,id=n0", "-device", "e1000,netdev=n0",
       "-device", "VGA,xres=1280,yres=800,vgamem_mb=32",
       "-device", "qemu-xhci,id=xhci", "-device", "usb-tablet,bus=xhci.0", "-device", "usb-kbd,bus=xhci.0"]
p = subprocess.Popen(cmd, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
QC = {" ": ["spc"], "/": ["slash"], ".": ["dot"], ";": ["semicolon"], "-": ["minus"], "=": ["equal"],
      ">": ["shift", "dot"], "<": ["shift", "comma"], "&": ["shift", "7"], "|": ["shift", "backslash"],
      "'": ["apostrophe"], '"': ["shift", "apostrophe"], ",": ["comma"], "(": ["shift", "9"],
      ")": ["shift", "0"], "$": ["shift", "4"], "!": ["shift", "1"], "*": ["shift", "8"],
      "?": ["shift", "slash"], "_": ["shift", "minus"], "+": ["shift", "equal"], "#": ["shift", "3"],
      ":": ["shift", "semicolon"], "@": ["shift", "2"]}
def main():
    time.sleep(2)
    q = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    for _ in range(50):
        try: q.connect(qmp); break
        except Exception: time.sleep(0.2)
    qf = q.makefile("rwb"); qf.readline(); qf.write(b'{"execute":"qmp_capabilities"}\n'); qf.flush(); qf.readline()
    def k(keys, hold=40):
        qf.write((json.dumps({"execute": "send-key", "arguments": {"keys": [{"type": "qcode", "data": c} for c in keys], "hold-time": hold}}) + "\n").encode()); qf.flush(); qf.readline()
    def typ(text, delay=0.07):
        for ch in text:
            if ch.isupper(): k(["shift", ch.lower()]); time.sleep(delay)
            elif ch in QC: k(QC[ch]); time.sleep(delay)
            elif ch == "\n": k(["ret"]); time.sleep(0.3)
            else: k([ch]); time.sleep(delay)
    time.sleep(5)
    for _ in range(10): k(["ret"]); time.sleep(0.5)
    time.sleep(60)
    logged_in = False
    for attempt in range(40):
        with lock: results.pop("/ping", None)
        time.sleep(1.0)
        typ("root\n"); time.sleep(1.5); typ("password\n"); time.sleep(2.0)
        typ("curl -sS -d x http://10.0.2.2:18080/ping\n", delay=0.05)
        for _ in range(12):
            with lock:
                if "/ping" in results: logged_in = True; break
            time.sleep(0.3)
        if logged_in: break
        time.sleep(2)
    if not logged_in: print("LOGIN FAILED", flush=True); return
    print("logged in", flush=True)
    typ("pkill virtio-netd; pkill virtio-blkd\n", delay=0.05)
    typ("curl -sS -o /tmp/e http://10.0.2.2:18080/evcore; chmod +x /tmp/e\n", delay=0.05)
    time.sleep(3)
    typ("curl -sS -o /tmp/t.sh http://10.0.2.2:18080/t.sh\n", delay=0.05)
    time.sleep(1)
    typ("sh /tmp/t.sh\n", delay=0.05)
    for _ in range(80):
        with lock:
            if "/res_evio" in results: break
        time.sleep(0.5)
    with lock:
        print("EVIO RESULT:\n" + results.get("/res_evio", b"").decode("utf-8", "replace")[:3000], flush=True)
try:
    main()
finally:
    try: p.kill()
    except Exception: pass
    try: httpd.shutdown()
    except Exception: pass
