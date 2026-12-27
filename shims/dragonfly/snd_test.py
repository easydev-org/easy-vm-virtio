#!/usr/bin/env python3
"""DragonFly BSD 6.4 end-to-end test for the native sound(4) virtio-snd PCM driver.

Boots the FileOS DragonFly disk with a QEMU virtio-sound-pci device backed by
a WAV audiodev, uploads sound.ko + evcore.ko through the agent, loads them,
writes a 32 KiB PCM stream to /dev/dsp and checks that /dev/sndstat lists the
PCM device and that the WAV sink captured non-silent samples.

Env:
  EVCORE_DF_DISK  DragonFly FileOS raw disk (default fromghcr FileOS image)
  EVCORE_DF_SOUND sound.ko matching the kernel
  EVCORE_DF_KO    evcore.ko to load
"""
import os, pathlib, shutil, sys, time, struct
sys.path.insert(0, os.environ.get("FILEOS_PY", "/root/ef6"))
from fileos.launch import Appliance

DISK = os.environ.get("EVCORE_DF_DISK",
    "/disks/easyfsmod/fromghcr/FileOS-1.0-dragonfly-amd64.raw")
SOUND = os.environ.get("EVCORE_DF_SOUND", "/tmp/df_sound.ko")
KO = os.environ.get("EVCORE_DF_KO",
    os.path.join(os.path.dirname(os.path.abspath(__file__)), "evcore.ko"))
WORK = pathlib.Path("/tmp/df_snd_w")
shutil.rmtree(WORK, ignore_errors=True)
WORK.mkdir(parents=True)
wav = WORK / "snd.wav"
tdata = bytes((i * 73 + 19) & 0xff for i in range(32768))
extra = ["-audiodev", "wav,id=a0,path=%s" % wav,
         "-device", "virtio-sound-pci,audiodev=a0,disable-legacy=on"]
a = Appliance(WORK / "vm", kernel=None, appliance_disk=DISK, target=None,
              machine="q35,accel=kvm,vmport=off", boot_mode="firmware", hotplug_usb=True,
              usb_ctrl="qemu-xhci", mem_mib=1024, smp=1, accel="kvm", cpu="Skylake-Client-v4",
              ovmf_code="/usr/share/OVMF/OVMF_CODE_4M.fd",
              ovmf_vars="/usr/share/OVMF/OVMF_VARS_4M.fd", extra=extra)
script = """#!/bin/sh
exec >/dev/console 2>&1
echo SCRIPT_BEGIN
chmod 644 /tmp/sound.ko /tmp/evcore.ko
kldload /tmp/sound.ko; echo SND=$?
kldload /tmp/evcore.ko; echo KLD=$?
sleep 2
echo SNDSTAT
cat /dev/sndstat
echo DEV
ls -l /dev/dsp* /dev/mixer*
echo PLAY
cat /tmp/t.raw > /dev/dsp
echo DSP_RC=$?
sleep 3
echo SCRIPT_DONE
"""
try:
    a.start(agent_timeout=180)
    ag = a.agent()
    ag.write("/tmp/sound.ko", pathlib.Path(SOUND).read_bytes())
    ag.write("/tmp/evcore.ko", pathlib.Path(KO).read_bytes())
    ag.write("/tmp/t.raw", tdata)
    rcf = WORK / "run.sh"
    rcf.write_text(script)
    ag.write("/tmp/run.sh", rcf.read_bytes())
    rc, out = ag.exec("chmod 755 /tmp/run.sh; (/tmp/run.sh &) ; echo STARTED", timeout=30)
    time.sleep(10)
finally:
    try:
        a.stop()
    except Exception:
        pass
t = (WORK / "vm" / "console.log").read_bytes().replace(b"\0", b"").decode("utf-8", "replace") \
    if (WORK / "vm" / "console.log").exists() else ""
i = t.find("SCRIPT_BEGIN")
print(t[i:i + 3000] if i >= 0 else t[-1500:])
nz = 0
if wav.exists():
    raw = wav.read_bytes()
    off = raw.find(b"data")
    fmt = raw.find(b"fmt ")
    print("WAV", len(raw), fmt, off)
    if fmt >= 0 and off >= 0:
        tag, ch, rate = struct.unpack_from("<HHI", raw, fmt + 8)
        bits = struct.unpack_from("<H", raw, fmt + 22)[0]
        pay = raw[off + 8:]
        vals = struct.unpack("<" + "h" * (len(pay) // 2), pay) if bits == 16 else ()
        nz = sum(1 for x in vals if x)
        print("WAV ch", ch, "rate", rate, "bits", bits, "bytes", len(pay), "nz", nz)
ok = ("pcm0: <Easy Hypervisor virtio-snd PCM> (play) default" in t
      and "DSP_RC=0" in t and "SCRIPT_DONE" in t and nz > 100)
print("DRAGONFLY_SND_TEST", "PASS" if ok else "FAIL")
