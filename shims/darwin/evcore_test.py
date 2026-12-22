import os, pathlib, subprocess, time, sys, shutil
sys.path.insert(0, '/root/ef6')
from fileos.agent import ReverseAgentServer
work = pathlib.Path('/tmp/pd_evcore_w'); shutil.rmtree(work, ignore_errors=True); work.mkdir(parents=True)
disk = work/'disk.raw'
subprocess.run(['zstd','-d','-q','-f','/disks/work/pd_evcore.raw.zst','-o',str(disk)], check=True)
srv = ReverseAgentServer(47590).start()
qmp = str(work/'pd.qmp'); varsfd = work/'pd_vars.fd'
shutil.copy2('/usr/share/OVMF/OVMF_VARS_4M.fd', varsfd)
blk = work/'blk.raw'; blk.write_bytes(b'\0'*(4*1024*1024))
cmd = ["qemu-system-x86_64", "-machine", "q35,accel=kvm,vmport=off", "-cpu", "Skylake-Client-v4",
       "-smp", "4", "-m", "4096", "-display", "none", "-serial", "file:%s" % (work/'pd_serial.log'),
       "-qmp", "unix:%s,server=on,wait=off" % qmp,
       "-drive", "if=pflash,format=raw,readonly=on,file=/usr/share/OVMF/OVMF_CODE_4M.fd",
       "-drive", "if=pflash,format=raw,file=%s" % varsfd,
       "-drive", "file=%s,if=none,format=raw,id=d" % disk,
       "-device", "ide-hd,drive=d,bus=ide.0,bootindex=0",
       "-drive", "file=%s,if=none,format=raw,id=vb" % blk,
       "-device", "virtio-blk-pci-non-transitional,drive=vb",
       "-device", "virtio-rng-pci-non-transitional",
       "-device", "virtio-balloon-pci-non-transitional",
       "-netdev", "user,id=n", "-device", "e1000,netdev=n",
       "-netdev", "user,id=vn", "-device", "virtio-net-pci-non-transitional,netdev=vn",
       "-chardev", "socket,id=ser0,path=%s,server=off" % (work/'vser.sock'),
       "-device", "virtio-serial-pci-non-transitional", "-device", "virtserialport,chardev=ser0,name=fileos"]
import socket as _s
ls = _s.socket(_s.AF_UNIX, _s.SOCK_STREAM); ls.bind(str(work/'vser.sock')); ls.listen(1)
p = subprocess.Popen(cmd, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
try:
    deadline = time.time() + 180
    while time.time() < deadline:
        if srv.conn is not None:
            try:
                if srv.healthz(): break
            except Exception: pass
        time.sleep(2)
    else:
        print("NO AGENT"); print((work/'pd_serial.log').read_text(errors='replace')[-3000:]); raise SystemExit(1)
    a = srv.agent()
    print("DARWIN INFO:", a.info(), flush=True)
    rc, o = a.exec("dmesg", timeout=30)
    txt = o or ''
    for l in txt.splitlines():
        if any(k in l for k in ['evcore','EV','Easydev','IOCatalog','Kext','kext','VirtIO','PCI','match']):
            print(l, flush=True)
    rc, o = a.exec("ioreg -l -w0 | grep -A2 -i evcore | head -20", timeout=30)
    print("IOREG:", (o or '')[-1500:], flush=True)
finally:
    try: p.terminate(); p.wait(5)
    except Exception:
        try: p.kill()
        except Exception: pass
    try: srv.close()
    except Exception: pass
