#!/usr/bin/env python3
"""Real macOS 14 end-to-end test for the injected evcore.kext.

Boots a macOS 14 disk with an OpenCore ESP whose `Kernel/Add` contains
`evcore.kext` (injected as a prelinked kext, `MH_KEXT_BUNDLE` converted by
`macho2kext.py`).  The kext claims every modern virtio PCI function
(`1af4:1040..107f`); this script attaches one scratch device of each type as
non-transitional (`0x1041..0x1045`) and reads the self-test report the kext
writes to COM1 (`EVCORE_REPORT_BEGIN` .. `EVCORE_REPORT_END`).

The boot ESP and the macOS system disk stay transitional (`0x1000..0x1002`) so
the kext never touches them; the kext additionally refuses to write to any
virtio-blk larger than 16 MiB.

Environment (defaults point at kvmfs paths):
  EVCORE_BOOT_IMG   OpenCore ESP image with evcore.kext (default /tmp/boot-evcore.img)
  EVCORE_MAC_DISK   macOS 14 raw disk  (default /disks/work/repo-disks/macos14.raw)
  EVCORE_MAC_ROM    macos.rom          (default /disks/work/macfw/macos.rom)
  EVCORE_MAC_VARS   macos.vars         (default /disks/work/macfw/macos.vars)
  EVCORE_SECONDS    boot time to wait  (default 110)
"""
import os
import pathlib
import shutil
import socket
import subprocess
import sys
import threading
import time

work = pathlib.Path('/tmp/mac_evcore_w')
shutil.rmtree(work, ignore_errors=True)
work.mkdir(parents=True)

boot = os.environ.get('EVCORE_BOOT_IMG', '/tmp/boot-evcore.img')
disk = os.environ.get('EVCORE_MAC_DISK', '/disks/work/repo-disks/macos14.raw')
rom = os.environ.get('EVCORE_MAC_ROM', '/disks/work/macfw/macos.rom')
vars_in = os.environ.get('EVCORE_MAC_VARS', '/disks/work/macfw/macos.vars')
seconds = int(os.environ.get('EVCORE_SECONDS', '110'))
ser = work / 'serial.log'
shutil.copy2(vars_in, work / 'vars.fd')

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

# Host end of the virtio-serial port: QEMU only sends PORT_OPEN after a client
# connects, which the kext waits for (port > 0).
vser = work / 'vser.sock'
ls = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
ls.bind(str(vser))
ls.listen(1)

CPU = ("Skylake-Client-v4,vendor=GenuineIntel,vmx=off,vmware-cpuid-freq=on,-pdpe1gb,"
       "+invtsc,+ssse3,+sse4.2,+popcnt,+avx,+avx2,+aes,+fma,+bmi1,+bmi2,+smep,+xsave,"
       "+xsaveopt,+xgetbv1,+movbe,+rdrand,check")
which = os.environ.get('EVCORE_EXTRA', 'input,p9,scsi,gpu,snd').split(',')
if os.environ.get('EVCORE_OLDONLY') == '1':
    which = []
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
    extra_devs += ["-audiodev", "none,id=a0",
                   "-device", "virtio-sound-pci,audiodev=a0,disable-legacy=on"]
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
cmd = ["qemu-system-x86_64", "-machine", machine, "-m", "12288",
       "-cpu", CPU, "-smp", "4,sockets=1,dies=1,cores=4,threads=1",
       "-drive", "if=pflash,format=raw,readonly=on,file=%s" % rom,
       "-drive", "if=pflash,format=raw,file=%s" % (work / 'vars.fd'),
       # scratch devices: modern (non-transitional) IDs 0x104x
       "-drive", "file=%s,if=none,format=raw,id=vb" % blk,
       "-device", "virtio-blk-pci-non-transitional,drive=vb",
       "-device", "virtio-rng-pci-non-transitional",
       "-device", "virtio-balloon-pci-non-transitional",
       "-device", "virtio-net-pci-non-transitional,netdev=net1",
       "-netdev", "user,id=net1,net=10.99.0.0/24,host=10.99.0.1",
       "-chardev", "socket,id=vser0,path=%s,server=off" % vser,
       "-device", "virtio-serial-pci-non-transitional",
       "-device", "virtserialport,chardev=vser0,name=fileos",
       *extra_devs,
       # OpenCore ESP and macOS disk stay transitional so the kext ignores them
       "-drive", "file=%s,format=raw,if=none,id=oc" % boot,
       "-device", "virtio-blk-pci,drive=oc,bootindex=0",
       "-drive", "file=%s,if=none,format=raw,id=target" % disk,
       "-device", "virtio-blk-pci,drive=target,bootindex=1",
       "-netdev", "user,id=net0,net=172.30.0.0/24,host=172.30.0.1",
       "-device", "virtio-net-pci,netdev=net0,mac=52:54:00:56:4d:01",
       "-chardev", "file,id=dbg,path=%s" % ser,
       "-device", "isa-serial,chardev=dbg",
       "-global", "ICH9-LPC.disable_s3=1",
       "-global", "ICH9-LPC.disable_s4=1",
       "-display", "none"]

p = subprocess.Popen(cmd, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)


def acceptor():
    try:
        conn, _ = ls.accept()
        while conn.recv(4096):
            pass
    except Exception:
        pass


threading.Thread(target=acceptor, daemon=True).start()

keys = ['BLK_TEST PASS', 'RNG_TEST PASS', 'BALLOON_TEST PASS',
        'NET_TEST PASS', 'SERIAL_TEST PASS']
KMAP = {'input': 'INPUT_TEST PASS', 'p9': 'P9_TEST PASS', 'scsi': 'SCSI_TEST PASS',
        'gpu': 'GPU_TEST PASS', 'snd': 'SND_TEST PASS', 'vsock': 'VSOCK_TEST PASS'}
keys += [KMAP[w] for w in which]
ok = False
try:
    deadline = time.time() + seconds
    while time.time() < deadline:
        if ser.exists():
            txt = ser.read_bytes().decode('latin-1', errors='replace')
            # all five devices start concurrently and COM1 is shared with the
            # verbose kernel log, so wait until every self-test line arrived
            if all(k in txt for k in keys):
                break
        time.sleep(2)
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
        ls.close()
    except Exception:
        pass
    if vsock_backend is not None:
        try:
            vsock_backend.terminate()
        except Exception:
            pass

text = ser.read_bytes().decode('latin-1', errors='replace') if ser.exists() else ''
for line in text.replace('\r', '\n').splitlines():
    if any(k in line for k in ['_TEST ', 'EVCORE_REPORT_', 'panic']):
        print(line[:220])
ok = all(k in text for k in keys)
for k in keys:
    print("%s: %s" % (k, "FOUND" if k in text else "MISSING"))
print("MACOS_EVCORE_TEST", "PASS" if ok else "FAIL")
sys.exit(0 if ok else 1)
