#!/usr/bin/env python3
"""Windows (WinPE x64) end-to-end test for the WDM driver `evcore.sys`.

Boots the remastered FileOS WinPE ISO (which loads `X:\\evcore\\evcore.sys` with
`drvload` from startnet.cmd) under QEMU/KVM with virtio-blk, virtio-rng,
virtio-balloon, virtio-net and virtio-serial attached, then reads the driver
report `X:\\Windows\\evcore-report.txt` and `X:\\evcore-load.log` through the
reverse agent.

The ISO is expected at $EVCORE_WINPE_ISO (default /tmp/winpe-evcore.iso); the
agent port 47590 is fixed by the WinPE FileOS starter.
"""
import os, pathlib, subprocess, time, socket, sys, shutil
sys.path.insert(0, '/root/ef6')
from fileos.agent import ReverseAgentServer

work = pathlib.Path('/tmp/win_evcore_w')
shutil.rmtree(work, ignore_errors=True)
work.mkdir(parents=True)
iso = os.environ.get('EVCORE_WINPE_ISO', '/tmp/winpe-evcore.iso')
blk = work / 'blk.raw'
with open(blk, 'wb') as f:
    f.truncate(4 * 1024 * 1024)
qmp = str(work / 'win.qmp')
varsfd = work / 'vars.fd'
shutil.copy2('/usr/share/OVMF/OVMF_VARS_4M.fd', varsfd)
srv = ReverseAgentServer(47590).start()

cmd = ["qemu-system-x86_64", "-machine", "q35,accel=kvm,vmport=off", "-cpu", "Skylake-Client-v4",
       "-smp", "4", "-m", "4096", "-display", "none",
       "-qmp", "unix:%s,server=on,wait=off" % qmp,
       "-drive", "if=pflash,format=raw,readonly=on,file=/usr/share/OVMF/OVMF_CODE_4M.fd",
       "-drive", "if=pflash,format=raw,file=%s" % varsfd,
       "-drive", "file=%s,media=cdrom,readonly=on,if=none,id=cd" % iso,
       "-device", "ide-cd,drive=cd,bootindex=0",
       "-netdev", "user,id=n", "-device", "e1000,netdev=n",
       "-drive", "file=%s,if=none,format=raw,id=vb" % blk,
       "-device", "virtio-blk-pci-non-transitional,drive=vb",
       "-device", "virtio-rng-pci-non-transitional",
       "-device", "virtio-balloon-pci-non-transitional",
       "-netdev", "user,id=vn", "-device", "virtio-net-pci-non-transitional,netdev=vn",
       "-chardev", "socket,id=ser0,path=%s,server=off" % (work / 'vser.sock'),
       "-device", "virtio-serial-pci-non-transitional",
       "-device", "virtserialport,chardev=ser0,name=fileos"]
ls = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
ls.bind(str(work / 'vser.sock'))
ls.listen(1)
p = subprocess.Popen(cmd, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
ok = False
try:
    deadline = time.time() + 360
    while time.time() < deadline:
        if srv.conn is not None:
            try:
                if srv.healthz():
                    break
            except Exception:
                pass
        time.sleep(2)
    else:
        print("NO AGENT", flush=True)
        raise SystemExit(1)
    a = srv.agent()
    print("WINPE INFO:", a.info(), flush=True)
    for c in [r"type X:\evcore-load.log", r"type X:\Windows\evcore-report.txt",
              r"sc query evcore"]:
        rc, o = a.exec(c, timeout=30)
        print("=== [%d] %s\n%s" % (rc, c, (o or '').strip()[-4000:]), flush=True)
    rc, o = a.exec(r"type X:\Windows\evcore-report.txt", timeout=30)
    o = o or ''
    for k in ['BLK_TEST PASS', 'RNG_TEST PASS', 'BALLOON_TEST PASS', 'NET_TEST PASS', 'SERIAL_TEST PASS']:
        print("%s: %s" % (k, "FOUND" if k in o else "MISSING"), flush=True)
        if k not in o:
            ok = False
    ok = all(k in o for k in ['BLK_TEST PASS', 'RNG_TEST PASS', 'BALLOON_TEST PASS',
                              'NET_TEST PASS', 'SERIAL_TEST PASS'])
finally:
    try:
        p.terminate(); p.wait(5)
    except Exception:
        try:
            p.kill()
        except Exception:
            pass
    try:
        srv.close()
    except Exception:
        pass
    try:
        ls.close()
    except Exception:
        pass
print("WIN_EVCORE_TEST", "PASS" if ok else "FAIL")
sys.exit(0 if ok else 1)
