import os, pathlib, subprocess, time, socket, sys, shutil
sys.path.insert(0, '/root/ef6')
from fileos.agent import ReverseAgentServer
work = pathlib.Path('/tmp/haiku_evcore_w'); shutil.rmtree(work, ignore_errors=True); work.mkdir(parents=True)
disk = work/'disk.raw'
subprocess.run(['zstd','-d','-q','-f','/disks/work/haiku_evcore.raw.zst','-o',str(disk)], check=True)
srv = ReverseAgentServer(47590).start()
qmp = str(work/'haiku.qmp')
ser = work/'serial.log'
blk = work/'blk.raw'; blk.write_bytes(b'\0'*(4*1024*1024))
cmd = ["qemu-system-x86_64", "-machine", "q35,accel=kvm,vmport=off", "-cpu", "Skylake-Client-v4",
       "-smp", "2", "-m", "1024", "-display", "none",
       "-serial", "file:%s" % ser,
       "-qmp", "unix:%s,server=on,wait=off" % qmp,
       "-drive", "file=%s,if=none,format=raw,id=target" % disk,
       "-device", "ide-hd,drive=target,bus=ide.0,bootindex=0",
       "-netdev", "user,id=agentnet", "-device", "e1000,netdev=agentnet",
       "-drive", "file=%s,if=none,format=raw,id=vb" % blk,
       "-device", "virtio-blk-pci-non-transitional,drive=vb",
       "-device", "virtio-rng-pci-non-transitional",
       "-device", "virtio-balloon-pci-non-transitional",
       "-netdev", "user,id=vnet", "-device", "virtio-net-pci-non-transitional,netdev=vnet",
       "-chardev", "socket,id=ser0,path=%s,server=off" % (work/'vserial.sock'),
       "-device", "virtio-serial-pci-non-transitional", "-device", "virtserialport,chardev=ser0,name=fileos"]
# virtio-serial chardev server=off needs a listener socket
import socket as _s
ls = _s.socket(_s.AF_UNIX, _s.SOCK_STREAM); ls.bind(str(work/'vserial.sock')); ls.listen(1)
p = subprocess.Popen(cmd, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
try:
    for _ in range(150):
        if os.path.exists(qmp): break
        time.sleep(0.1)
    q = socket.socket(socket.AF_UNIX); q.connect(qmp); qf = q.makefile('rwb')
    qf.readline(); qf.write(b'{"execute":"qmp_capabilities"}\n'); qf.flush(); qf.readline()
    deadline = time.time() + 180
    sent = 0
    while time.time() < deadline:
        if srv.conn is not None and srv.healthz(): break
        if sent < 30:
            try:
                qf.write(b'{"execute":"send-key","arguments":{"keys":[{"type":"qcode","data":"ret"}]}}\n'); qf.flush(); qf.readline()
            except Exception: pass
            sent += 1
        time.sleep(1)
    else:
        print("SERIAL:", ser.read_text(errors='replace')[-3000:])
        raise SystemExit("agent never answered")
    a = srv.agent()
    print("HAIKU INFO:", a.info(), flush=True)
    rc, o = a.exec("cat /dev/evcore", timeout=30)
    print("=== cat /dev/evcore rc=%d\n%s" % (rc, (o or '').strip()[-3000:]), flush=True)
    rc, o = a.exec("ls -la /dev/evcore /dev/misc 2>&1", timeout=30)
    print("=== ls rc=%d\n%s" % (rc, (o or '').strip()[-800:]), flush=True)
finally:
    try: p.terminate(); p.wait(5)
    except Exception:
        try: p.kill()
        except Exception: pass
    try: srv.close()
    except Exception: pass
    print("=== SERIAL TAIL ===\n" + ser.read_text(errors='replace')[-4000:])
