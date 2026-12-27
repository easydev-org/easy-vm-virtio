#!/usr/bin/env python3
"""FreeBSD 15.2 end-to-end test for the native sound(4) virtio-snd PCM driver.

Boots the FreeBSD FileOS UFS root (ESP has sound.ko + evcore.ko; loader.conf loads
sound then evcore), with a QEMU virtio-sound-pci device backed by a WAV audiodev.
The guest rc.local loads evcore.ko, prints /dev/sndstat, writes random PCM to
/dev/dsp0 and exits; the test verifies the `evcore_snd0` sound(4) device and that
the WAV sink captured non-silent samples.

Env:
  EVCORE_FB_DISK   FreeBSD raw disk whose ESP has sound.ko + evcore.ko (required)
  EVCORE_FB_ROOT   FreeBSD UFS root tree used to regenerate root.ufs (optional)
  EVCORE_FB_MAKEFS FreeBSD makefs binary (optional)
"""
import os, pathlib, shutil, subprocess, time, struct
work=pathlib.Path("/tmp/fb_snd_w"); shutil.rmtree(work, ignore_errors=True); work.mkdir(parents=True)
shutil.copy2(os.environ.get("EVCORE_FB_DISK","/tmp/fb_snd.raw"), work/"disk.raw")
shutil.copy2("/usr/share/OVMF/OVMF_VARS_4M.fd", work/"vars.fd")
# patch rc.local in root ufs via makefs rebuild? Use existing /tmp/fbroot and remake ufs
root=pathlib.Path(os.environ.get("EVCORE_FB_ROOT","/tmp/fbroot"))
rc=root/"etc/rc.local"
rc.write_text("""#!/bin/sh
echo FILEOS_RC_LOCAL
kldload /boot/modules/evcore.ko 2>/dev/null
kldstat | grep evcore
echo SNDSTAT_BEGIN
cat /dev/sndstat 2>&1 | head -20
echo DEVLS
ls -l /dev/dsp* /dev/mixer* /dev/sndstat 2>&1
dd if=/dev/urandom of=/tmp/t.raw bs=4096 count=32 2>/dev/null
ls -l /tmp/t.raw
echo PLAY_BEGIN
cat /tmp/t.raw > /dev/dsp0 2>&1
echo CAT_RC=$?
echo PLAY_END
echo FB_DONE
""")
rc.chmod(0o755)
MAKEFS=os.environ.get("EVCORE_FB_MAKEFS","/disks/easyfsmod/kbuild/freebsd-15.2/obj/disks/easyfsmod/kbuild/freebsd-15.2/usr/src/amd64.amd64/tmp/legacy/bin/makefs")
subprocess.run([MAKEFS,"-t","ffs","-o","version=2","-s","128m","-f","20000",str(work/"root.ufs"),str(root)],check=True,capture_output=True)
# assemble raw disk: copy fb_snd.raw (has esp + root layout), replace root partition at offset 133120
shutil.copy2(os.environ.get("EVCORE_FB_DISK","/tmp/fb_snd.raw"), work/"disk.raw")
with open(work/"disk.raw","r+b") as f:
    f.seek(133120*512); f.write((work/"root.ufs").read_bytes())
ser=work/"serial.log"; wav=work/"snd.wav"
cmd=["qemu-system-x86_64","-machine","q35,accel=kvm,vmport=off","-cpu","Skylake-Client-v4",
     "-smp","2","-m","1024","-display","none",
     "-drive","if=pflash,format=raw,readonly=on,file=/usr/share/OVMF/OVMF_CODE_4M.fd",
     "-drive","if=pflash,format=raw,file=%s"%(work/"vars.fd"),
     "-serial","file:%s"%ser,
     "-drive","file=%s,if=none,format=raw,id=hd0"%(work/"disk.raw"),
     "-device","virtio-blk-pci,drive=hd0,bootindex=0,disable-modern=on",
     "-device","virtio-rng-pci-non-transitional",
     "-device","virtio-keyboard-pci,disable-legacy=on",
     "-device","virtio-balloon-pci-non-transitional",
     "-audiodev","wav,id=a0,path=%s"%wav,
     "-device","virtio-sound-pci,audiodev=a0,disable-legacy=on"]
p=subprocess.Popen(cmd,stdout=subprocess.DEVNULL,stderr=open(str(work/"qemu.err"),"wb"))
try:
    dl=time.time()+180
    while time.time()<dl:
        if ser.exists():
            t=ser.read_bytes().replace(b"\0",b"").decode("utf-8","replace")
            if "FB_DONE" in t or "panic:" in t or "Fatal trap" in t: break
        time.sleep(2)
    time.sleep(2)
finally:
    p.terminate()
    try:p.wait(5)
    except Exception:p.kill()
t=ser.read_bytes().replace(b"\0",b"").decode("utf-8","replace") if ser.exists() else ""
i=t.find("FILEOS_RC_LOCAL")
print(t[i:i+2500] if i>=0 else t[-1500:])
ok = False
if wav.exists():
    raw=wav.read_bytes(); off=raw.find(b"data"); fmt=raw.find(b"fmt ")
    print("WAV",len(raw),fmt,off)
    if fmt>=0 and off>=0:
        tag,ch,rate=struct.unpack_from("<HHI",raw,fmt+8); bits=struct.unpack_from("<H",raw,fmt+22)[0]
        pay=raw[off+8:]
        vals=struct.unpack("<"+"h"*(len(pay)//2),pay) if bits==16 else ()
        nz=sum(1 for x in vals if x)
        print("WAV ch",ch,"rate",rate,"bits",bits,"bytes",len(pay),"nz",nz)
        ok = ("evcore_snd0" in t and "CAT_RC=0" in t and nz > 100)
print("FREEBSD_SND_TEST", "PASS" if ok else "FAIL")
