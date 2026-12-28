#!/usr/bin/env python3
"""Redox OS (0.9-style FileOS image) end-to-end test for native virtio-snd.

Builds nothing: it takes a Redox root tree (the FileOS scratch root with the
Redox 0.9 initfs), injects the freshly built `evcore09` binary as
`/usr/local/bin/evcore` and an `/etc/rc.fileos` that starts evcore, waits for
the native `/scheme/audio` scheme and writes 64 KiB of random PCM via
`dd if=/dev/urandom of=/scheme/audio`, then boots the image under QEMU with a
`virtio-sound-pci,audiodev=wav` sink and checks the WAV for non-silent samples.

Env:
  EVCORE_REDOX_SUPPORT  support dir (default /tmp/redox)
  EVCORE_REDOX_ROOT     root tree    (default <support>/build7/scratch-root)
  EVCORE_REDOX_BASE     base raw disk(default <support>/build7/redox-scratch.raw)
  EVCORE_REDOX_EVCORE   evcore09 binary (default /tmp/evcore09_new)
"""
import pathlib, shutil, subprocess, time, socket, re, struct, os

SUP = pathlib.Path(os.environ.get("EVCORE_REDOX_SUPPORT", "/tmp/redox"))
ROOT = pathlib.Path(os.environ.get("EVCORE_REDOX_ROOT", str(SUP / "build7/scratch-root")))
BASE = pathlib.Path(os.environ.get("EVCORE_REDOX_BASE", str(SUP / "build7/redox-scratch.raw")))
EVCORE = pathlib.Path(os.environ.get("EVCORE_REDOX_EVCORE", "/tmp/evcore09_new"))
ARFS = SUP / "tools/redoxfs-ar"

WORK = pathlib.Path("/tmp/redox_snd_w")
shutil.rmtree(WORK, ignore_errors=True)
WORK.mkdir(parents=True)

RC = """# native Redox userland startup: PCI driver spawner + evcore (virtio-snd -> /scheme/audio)
export PATH=/bin
/usr/bin/mkdir -p /tmp /var/run /var/log
/usr/bin/pcid /etc/pcid.d/ >/var/log/pcid.log 2>&1 &
echo RC_FILEOS_START
exec </dev/console >/dev/console 2>&1
/usr/local/bin/evcore 2>&1 &
sleep 3
echo RC_AUDIO_BEGIN
dd if=/dev/urandom of=/scheme/audio bs=4096 count=16 2>&1
echo AUDIO_WR_RC=$?
sleep 1
echo RC_AUDIO_DONE
while true; do /usr/bin/sleep 3600; done
"""

shutil.copy2(EVCORE, ROOT / "usr/local/bin/evcore")
(ROOT / "usr/local/bin/evcore").chmod(0o755)
(ROOT / "etc/rc.fileos").write_text(RC)
(ROOT / "etc/rc.fileos").chmod(0o755)

part = WORK / "root.img"
subprocess.run(["truncate", "-s", "446M", str(part)], check=True)
subprocess.run([str(ARFS), str(part), str(ROOT)], check=True, capture_output=True)

disk = WORK / "disk.raw"
shutil.copy2(BASE, disk)
with open(disk, "r+b") as f:
    f.seek(133120 * 512)
    f.write(part.read_bytes())

shutil.copy2("/usr/share/OVMF/OVMF_VARS_4M.fd", WORK / "vars.fd")
ser = WORK / "serial.log"
qmp = WORK / "r.qmp"
wav = WORK / "snd.wav"
cmd = ["qemu-system-x86_64", "-machine", "q35,accel=kvm,vmport=off", "-cpu", "Skylake-Client-v4",
       "-smp", "2", "-m", "1024", "-display", "none",
       "-drive", "if=pflash,format=raw,readonly=on,file=/usr/share/OVMF/OVMF_CODE_4M.fd",
       "-drive", "if=pflash,format=raw,file=%s" % (WORK / "vars.fd"),
       "-serial", "file:%s" % ser, "-qmp", "unix:%s,server=on,wait=off" % qmp,
       "-drive", "file=%s,if=none,format=raw,id=hd0" % disk,
       "-device", "ich9-ahci,id=ahci", "-device", "ide-hd,drive=hd0,bus=ahci.0,bootindex=0",
       "-device", "virtio-rng-pci-non-transitional",
       "-audiodev", "wav,id=a0,path=%s" % wav,
       "-device", "virtio-sound-pci,audiodev=a0,disable-legacy=on"]
p = subprocess.Popen(cmd, stdout=subprocess.DEVNULL, stderr=open(str(WORK / "qemu.err"), "wb"))
try:
    time.sleep(3)
    q = socket.socket(socket.AF_UNIX); q.connect(str(qmp)); qf = q.makefile("rwb")
    qf.readline(); qf.write(b'{"execute":"qmp_capabilities"}\n'); qf.flush(); qf.readline()
    dl = time.time() + 120; sent = 0
    while time.time() < dl:
        if sent < 25:
            try:
                qf.write(b'{"execute":"send-key","arguments":{"keys":[{"type":"qcode","data":"ret"}]}}\n'); qf.flush(); qf.readline(); sent += 1
            except Exception:
                pass
        if ser.exists():
            t = ser.read_bytes().replace(b"\0", b"").decode("utf-8", "replace")
            if "RC_AUDIO_DONE" in t or "panic" in t:
                break
        time.sleep(1)
    time.sleep(2)
finally:
    p.terminate()
    try:
        p.wait(5)
    except Exception:
        p.kill()
t = ser.read_bytes().replace(b"\0", b"").decode("utf-8", "replace") if ser.exists() else ""
t = re.sub(r"\x1b\[[0-9;]*m", "", t)
i = t.find("RC_FILEOS_START")
print(t[i:i + 2500] if i >= 0 else t[-2000:])
nz = 0
if wav.exists():
    raw = wav.read_bytes()
    off = raw.find(b"data"); fmt = raw.find(b"fmt ")
    print("WAV", len(raw), fmt, off)
    if fmt >= 0 and off >= 0:
        tag, ch, rate = struct.unpack_from("<HHI", raw, fmt + 8)
        bits = struct.unpack_from("<H", raw, fmt + 22)[0]
        pay = raw[off + 8:]
        vals = struct.unpack("<" + "h" * (len(pay) // 2), pay) if bits == 16 else ()
        nz = sum(1 for x in vals if x)
        print("WAV ch", ch, "rate", rate, "bits", bits, "bytes", len(pay), "nz", nz)
ok = ("virtio-snd registered as native Redox /scheme/audio" in t and "AUDIO_WR_RC=0" in t
      and "RC_AUDIO_DONE" in t and nz > 100)
print("REDOX_SND_TEST", "PASS" if ok else "FAIL")
