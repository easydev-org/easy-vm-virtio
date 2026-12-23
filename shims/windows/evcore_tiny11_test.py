#!/usr/bin/env python3
"""Real Windows 11 (tiny11core) end-to-end test for `evcore.sys`.

Boots the published tiny11core disk (or a qcow2 copy of it).  The disk has
easyvm-agent baked in as a boot service (`-connect 172.30.0.1:47590`), reached
via QEMU user-net `net=172.30.0.0/24,host=172.30.0.1`.

Stage 1: enable testsigning, install the test CA into Root and
TrustedPublisher, push the Authenticode-signed driver, create the kernel
service and reboot the guest in place (`shutdown /r`).
Stage 2: after the agent reconnects, `sc.exe start evcore`, then check the five
self-test PASS lines in `\\Windows\\evcore-report.txt` (or the COM1 mirror).

The scratch virtio devices are attached as modern non-transitional functions
(1af4:1041..1045); the boot disk stays transitional virtio-blk.  The host side
of the virtio-serial port accepts one connection so QEMU sends PORT_OPEN.

Environment:
  EVCORE_DISK        tiny11core disk (default /tmp/tiny11core-fresh.qcow2)
  EVCORE_SYS         signed driver  (default /tmp/wintest/evcore.sys)
  EVCORE_CA_CERT     CA cert PEM    (default /tmp/wintest/ca.pem)
  EVCORE_BOOT_TIMEOUT seconds per boot (default 900)
  EVCORE_REPORT_DIR  work dir       (default /tmp/win_evcore_tiny_w)
"""
import os
import pathlib
import shutil
import socket
import subprocess
import sys
import threading
import time

sys.path.insert(0, '/root/ef6')
from fileos.agent import ReverseAgentServer

work = pathlib.Path(os.environ.get('EVCORE_REPORT_DIR', '/tmp/win_evcore_tiny_w'))
shutil.rmtree(work, ignore_errors=True)
work.mkdir(parents=True)

disk = os.environ.get('EVCORE_DISK', '/tmp/tiny11core-fresh.qcow2')
sys_driver = pathlib.Path(os.environ.get('EVCORE_SYS', '/tmp/wintest/evcore.sys'))
ca_cert = pathlib.Path(os.environ.get('EVCORE_CA_CERT', '/tmp/wintest/ca.pem'))
boot_timeout = int(os.environ.get('EVCORE_BOOT_TIMEOUT', '900'))
varsfd = work / 'vars.fd'
shutil.copy2('/usr/share/OVMF/OVMF_VARS_4M.fd', varsfd)
ser = work / 'serial.log'

blk = work / 'blk.raw'
with open(blk, 'wb') as f:
    mbr = bytearray(512)
    mbr[446:462] = bytes([0x80, 0, 0, 0, 0x0b, 0, 0, 0, 0, 8, 0, 0, 0xf0, 0x1f, 0, 0])
    mbr[510:512] = b'\x55\xaa'
    f.write(mbr)
    f.truncate(4 * 1024 * 1024)

share = work / 'share'
share.mkdir()
(share / 'hello.txt').write_text('hello from 9p host\n')
scsi = work / 'scsi.raw'
with open(scsi, 'wb') as f:
    f.truncate(4 * 1024 * 1024)

vser = work / 'vser.sock'
ls = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
ls.bind(str(vser))
ls.listen(1)


def acceptor():
    try:
        conn, _ = ls.accept()
        while conn.recv(4096):
            pass
    except Exception:
        pass


threading.Thread(target=acceptor, daemon=True).start()

which = os.environ.get('EVCORE_EXTRA', 'input,p9,scsi,gpu,snd').split(',')
extra_devs = []
if 'input' in which:
    extra_devs += ["-device", "virtio-keyboard-pci,disable-legacy=on"]
if 'p9' in which:
    extra_devs += ["-fsdev", "local,path=%s,security_model=none,id=p9dev" % share,
                   "-device", "virtio-9p-pci-non-transitional,fsdev=p9dev,mount_tag=evtest"]
if 'scsi' in which:
    extra_devs += ["-device", "virtio-scsi-pci-non-transitional,id=scsi0",
                   "-drive", "file=%s,if=none,format=raw,id=sd0" % scsi,
                   "-device", "scsi-hd,drive=sd0,bus=scsi0.0"]
if 'gpu' in which:
    extra_devs += ["-device", "virtio-gpu-pci,disable-legacy=on"]
if 'snd' in which:
    extra_devs += ["-audiodev", "none,id=a0", "-device", "virtio-sound-pci,audiodev=a0,disable-legacy=on"]
vsock_backend = None
machine = "q35,accel=kvm,vmport=off"
if 'vsock' in which:
    vsock_sock = work / 'vsock.sock'
    cands = [pathlib.Path(os.environ['EVCORE_VSOCK_BACKEND'])] if os.environ.get('EVCORE_VSOCK_BACKEND') else []
    cands += [pathlib.Path(__file__).resolve().parent.parent / 'linux-initramfs' / 'vhost_user_vsock.py',
              pathlib.Path('/tmp/vhost_user_vsock.py')]
    backend = next((c for c in cands if c.exists()), cands[-1])
    vsock_backend = subprocess.Popen([sys.executable, str(backend), str(vsock_sock)],
                                     stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    time.sleep(1)
    machine += ",memory-backend=mem"
    extra_devs += ["-object", "memory-backend-memfd,id=mem,size=12288M,share=on",
                   "-chardev", "socket,id=v0,path=%s,server=off" % vsock_sock,
                   "-device", "vhost-user-vsock-pci-non-transitional,chardev=v0"]
cmd = ["qemu-system-x86_64", "-machine", machine, "-cpu", "Skylake-Client-v4",
       "-smp", "4", "-m", "12288", "-display", "none",
       "-drive", "if=pflash,format=raw,readonly=on,file=/usr/share/OVMF/OVMF_CODE_4M.fd",
       "-drive", "if=pflash,format=raw,file=%s" % varsfd,
       "-drive", "file=%s,if=none,format=qcow2,id=target" % disk,
       "-device", "virtio-blk-pci,drive=target,bootindex=0",
       "-drive", "file=%s,if=none,format=raw,id=vb" % blk,
       "-device", "virtio-blk-pci-non-transitional,drive=vb",
       "-device", "virtio-rng-pci-non-transitional",
       "-device", "virtio-balloon-pci-non-transitional",
       "-netdev", "user,id=net1,net=10.99.0.0/24,host=10.99.0.1",
       "-device", "virtio-net-pci-non-transitional,netdev=net1,mac=52:54:00:56:4d:02",
       "-chardev", "socket,id=vser0,path=%s,server=off" % vser,
       "-device", "virtio-serial-pci-non-transitional",
       "-device", "virtserialport,chardev=vser0,name=fileos",
       *([] if os.environ.get('EVCORE_OLDONLY') == '1' else extra_devs),
       "-netdev", "user,id=net0,net=172.30.0.0/24,host=172.30.0.1",
       "-device", "virtio-net-pci,netdev=net0,mac=52:54:00:56:4d:01",
       "-chardev", "file,id=dbg,path=%s" % ser, "-device", "isa-serial,chardev=dbg"]

p = subprocess.Popen(cmd, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
srv = ReverseAgentServer(47590).start()
KEYS = ['BLK_TEST PASS', 'RNG_TEST PASS', 'BALLOON_TEST PASS', 'NET_TEST PASS', 'SERIAL_TEST PASS']
if os.environ.get('EVCORE_OLDONLY') != '1':
    KMAP = {'input': 'INPUT_TEST PASS', 'p9': 'P9_TEST PASS', 'scsi': 'SCSI_TEST PASS',
            'gpu': 'GPU_TEST PASS', 'snd': 'SND_TEST PASS', 'vsock': 'VSOCK_TEST PASS'}
    KEYS += [KMAP[w] for w in which]


def wait_agent(timeout, prev=None):
    deadline = time.time() + timeout
    while time.time() < deadline:
        if p.poll() is not None:
            return False
        if srv.conn is not None and srv.conn is not prev:
            try:
                if srv.healthz():
                    return True
            except Exception:
                pass
        time.sleep(3)
    return False


ok = False
try:
    if not wait_agent(boot_timeout):
        print("NO AGENT boot 1", flush=True)
        raise SystemExit(1)
    a = srv.agent()
    print("AGENT CONNECTED boot 1", flush=True)
    print("INFO", a.info(), flush=True)

    for c in ["cmd /c ver", "bcdedit /set testsigning on",
              "cmd /c mkdir C:\\Windows\\Temp\\evcore"]:
        rc, o = a.exec(c, timeout=60)
        print("=== [%d] %s\n%s" % (rc, c, (o or '')[-1200:]), flush=True)

    a.write('C:\\Windows\\Temp\\evcore\\evcore.sys', sys_driver.read_bytes())
    a.write('C:\\Windows\\Temp\\evcore\\ca.pem', ca_cert.read_bytes())
    print("pushed driver and CA", flush=True)
    for c in ["cmd /c copy /y C:\\Windows\\Temp\\evcore\\evcore.sys C:\\Windows\\System32\\drivers\\evcore.sys",
              "certutil -addstore -f Root C:\\Windows\\Temp\\evcore\\ca.pem",
              "certutil -addstore -f TrustedPublisher C:\\Windows\\Temp\\evcore\\ca.pem",
              "sc.exe create evcore type= kernel start= demand binPath= C:\\Windows\\System32\\drivers\\evcore.sys"]:
        rc, o = a.exec(c, timeout=90)
        print("=== [%d] %s\n%s" % (rc, c, (o or '')[-1200:]), flush=True)

    # Reboot the guest in place: QEMU keeps running and the agent service
    # dials back in after testsigning becomes active.
    old = srv.conn
    try:
        a.exec("shutdown /r /t 0 /f", timeout=10)
    except Exception:
        pass
    print("reboot requested, waiting for agent to redial", flush=True)
    if not wait_agent(boot_timeout, prev=old):
        print("NO AGENT after reboot", flush=True)
        raise SystemExit(1)
    a = srv.agent()
    print("AGENT CONNECTED boot 2", flush=True)

    for c in ["bcdedit /enum {current} | findstr /i testsigning",
              "sc.exe start evcore", "sc.exe query evcore",
              "cmd /c type C:\\Windows\\evcore-report.txt"]:
        rc, o = a.exec(c, timeout=90)
        print("=== [%d] %s\n%s" % (rc, c, (o or '')[-4000:]), flush=True)

    rc, o = a.exec("cmd /c type C:\\Windows\\evcore-report.txt", timeout=30)
    o = o or ''
    for k in KEYS:
        print("%s: %s" % (k, "FOUND" if k in o else "MISSING"), flush=True)
    ok = all(k in o for k in KEYS)

    com1 = ser.read_bytes().decode('latin-1', errors='replace') if ser.exists() else ''
    for line in com1.replace('\r', '\n').splitlines():
        if any(k in line for k in ['EVCORE', '_TEST ']):
            print("COM1:", line[:220])
    print("COM1 summary:", all(k in com1 for k in KEYS), flush=True)
    if not ok and all(k in com1 for k in KEYS):
        ok = True
finally:
    try:
        p.terminate()
        p.wait(5)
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
    if vsock_backend is not None:
        try:
            vsock_backend.terminate()
        except Exception:
            pass

print("WIN_TINY_EVCORE_TEST", "PASS" if ok else "FAIL")
sys.exit(0 if ok else 1)
