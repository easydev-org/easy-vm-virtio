#!/usr/bin/env python3
"""ReactOS x64 end-to-end test for the x86_64 WDM shim `evcore.sys`.

Boots the remastered ReactOS 0.4.17-dev x64 boot CD (Live image, which has
evcore.sys as a boot-start service in the SYSTEM hive) under QEMU/KVM and scans
the COM1 serial log for the shared self-test report (evcore mirrors its report
on COM1 because the live CD has no writable report path).

Notes measured on this image:
  * FreeLoader hangs on a virtio-blk disk present at boot, so rng/balloon/net/
    serial are attached at boot and blk is hot-plugged over QMP ~12.5 s after
    QEMU starts (after FreeLoader handed off to the kernel, before evcore's
    PCI scan); the LiveImg entry produces no COM1 kernel banner, so the
    hot-plug point is time-based, not log-based.
  * The serial test needs a live port, so a host unix socket serves the
    virtserialport chardev.
  * The debug COM1 kernel repeats its banner in KD packets; the report markers
    EVCORE_REPORT_BEGIN/END are plain text and survive in the same log.

The ISO is expected at $EVCORE_ROS_ISO (default /tmp/rxD.iso).
Only 64-bit ReactOS is supported (32-bit i686 is deprecated).
"""
import os, pathlib, socket, json, subprocess, time, sys

work = pathlib.Path('/tmp/rosx64_w')
work.mkdir(parents=True, exist_ok=True)
iso = os.environ.get('EVCORE_ROS_ISO', '/tmp/rxD.iso')
ser = work / 'serial.log'
qmp = work / 'qmp.sock'
vser = work / 'vser.sock'
for f in (ser, qmp, vser):
    if f.exists():
        f.unlink()

blk = work / 'blk.raw'
with open(blk, 'wb') as f:
    mbr = bytearray(512)
    mbr[446:462] = bytes([0x80, 0, 0, 0, 0x0b, 0, 0, 0, 0, 8, 0, 0, 0xf0, 0x1f, 0, 0])
    mbr[510:512] = b'\x55\xaa'
    f.write(mbr)
    f.truncate(4 * 1024 * 1024)

# Host end of the virtio-serial port (the guest port is opened on connect).
ls = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
ls.bind(str(vser))
ls.listen(1)

cmd = ["qemu-system-x86_64", "-machine", "pc,accel=kvm", "-cpu", "Skylake-Client-v4",
       "-smp", "2", "-m", "2048", "-display", "none",
       "-serial", "file:%s" % ser,
       "-qmp", "unix:%s,server=on,wait=off" % qmp,
       "-cdrom", iso, "-boot", "d",
       "-netdev", "user,id=vn",
       "-device", "virtio-rng-pci-non-transitional",
       "-device", "virtio-balloon-pci-non-transitional",
       "-device", "virtio-net-pci-non-transitional,netdev=vn",
       "-chardev", "socket,id=ser0,path=%s,server=off" % vser,
       "-device", "virtio-serial-pci-non-transitional",
       "-device", "virtserialport,chardev=ser0,name=fileos"]
if os.environ.get('EVCORE_ROS_EXTRA', '1') == '1':
    cmd += ["-device", "virtio-keyboard-pci,disable-legacy=on",
            "-device", "virtio-gpu-pci,disable-legacy=on",
            "-audiodev", "none,id=a0",
            "-device", "virtio-sound-pci,audiodev=a0,disable-legacy=on"]
p = subprocess.Popen(cmd, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)

keys = ['BLK_TEST PASS', 'RNG_TEST PASS', 'BALLOON_TEST PASS', 'NET_TEST PASS', 'SERIAL_TEST PASS']
if os.environ.get('EVCORE_ROS_EXTRA', '1') == '1':
    keys += ['INPUT_TEST PASS', 'GPU_TEST PASS', 'SND_TEST PASS']
ok = False
q = None
conn = None
try:
    for _ in range(100):
        if qmp.exists():
            break
        time.sleep(0.1)
    q = socket.socket(socket.AF_UNIX)
    q.connect(str(qmp))
    qf = q.makefile('rwb')

    def qcmd(obj):
        qf.write((json.dumps(obj) + '\n').encode())
        qf.flush()
        while True:
            line = qf.readline()
            if not line:
                return None
            o = json.loads(line)
            if 'return' in o or 'error' in o:
                return o

    qcmd({"execute": "qmp_capabilities"})
    plugged = False
    started = time.time()
    deadline = started + 360
    text = ''
    while time.time() < deadline:
        text = ser.read_bytes().decode('latin-1').replace('\x00', '') if ser.exists() else ''
        if not plugged and time.time() - started >= 12.5:
            qcmd({"execute": "blockdev-add", "arguments": {
                "driver": "raw", "node-name": "vb",
                "file": {"driver": "file", "filename": str(blk)}}})
            r = qcmd({"execute": "device_add", "arguments": {
                "driver": "virtio-blk-pci-non-transitional", "id": "vblk",
                "drive": "vb", "bus": "pci.0"}})
            print("hotplug blk:", r, flush=True)
            plugged = True
        if 'EVCORE_REPORT_END' in text and plugged:
            break
        time.sleep(0.1)
    text = ser.read_bytes().decode('latin-1').replace('\x00', '') if ser.exists() else ''
    i = text.find('EVCORE_REPORT_BEGIN')
    j = text.find('EVCORE_REPORT_END', i if i >= 0 else 0)
    report = text[i:j + 25] if i >= 0 and j >= 0 else ''
    print("=== EVCORE REPORT ===", flush=True)
    print(report, flush=True)
    for k in keys:
        print("%s: %s" % (k, "FOUND" if k in report else "MISSING"), flush=True)
    ok = all(k in report for k in keys)
finally:
    try:
        p.terminate(); p.wait(5)
    except Exception:
        try:
            p.kill()
        except Exception:
            pass
    for c in (q, conn, ls):
        try:
            if c:
                c.close()
        except Exception:
            pass
print("REACTOS_EVCORE_TEST", "PASS" if ok else "FAIL")
sys.exit(0 if ok else 1)
