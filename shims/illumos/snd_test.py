#!/usr/bin/env python3
"""illumos (OmniOS r151060) end-to-end test for the native audio(7D) virtio-snd driver.

Boots the OmniOS builder disk with a QEMU virtio-sound-pci device backed by a
WAV audiodev, installs evcore as the pci1af4,1059 driver (add_drv), reboots,
then compiles/runs a small OSS /dev/dsp0 writer (48 kHz stereo S16, 20 x 480
frames) and verifies /dev/sndstat lists `evcore#0 Easy Hypervisor virtio-snd`
and that the WAV sink captured non-silent PCM.

Env:
  QCOW2   OmniOS qcow2 (default /disks/easyfsmod/kbtest/il/omnios-r151060-build.qcow2)
  KEY     SSH key for the builder VM
  MODULE  evcore kmod built by shims/illumos/Makefile
"""
import sys, pathlib, subprocess, time, shutil, struct, os
sys.path.insert(0, os.environ.get("FILEOS_PY", "/tmp/ef6"))
from fileos.builder.anyvmvm import SshVM

KEY = os.environ.get("KEY", "/disks/easyfsmod/kbtest/il/omnios-r151060-build-host.id_rsa")
SRC = os.environ.get("QCOW2", "/disks/easyfsmod/kbtest/il/omnios-r151060-build.qcow2")
MODULE = os.environ.get("MODULE", os.path.join(os.path.dirname(os.path.abspath(__file__)), "evcore"))
WORK = pathlib.Path("/tmp/il_snd_test_w")
shutil.rmtree(WORK, ignore_errors=True)
WORK.mkdir(parents=True)
DISK = WORK / "omnios.qcow2"
subprocess.run(["cp", "--reflink=auto", SRC, str(DISK)], check=True)
wav = WORK / "snd.wav"
extra = ["-audiodev", "wav,id=a0,path=%s" % wav,
         "-device", "virtio-sound-pci,audiodev=a0,disable-legacy=on"]
real = subprocess.Popen
def fake(cmd, *a, **k):
    if isinstance(cmd, list) and cmd and cmd[0] == "qemu-system-x86_64":
        cmd = cmd + extra
    return real(cmd, *a, **k)
subprocess.Popen = fake

src = r'''
#include <stdio.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <stdint.h>
#define SNDCTL_DSP_SETFMT 0x60045005
#define SNDCTL_DSP_SPEED 0x60045002
#define SNDCTL_DSP_CHANNELS 0x60045006
#define SNDCTL_DSP_SYNC 0x5001
int main(void) {
    int fd = open("/dev/dsp0", O_WRONLY);
    if (fd < 0) { perror("open"); return 1; }
    int fmt = 0x10 /* AFMT_S16_LE */, rate = 48000, ch = 2;
    if (ioctl(fd, SNDCTL_DSP_SETFMT, &fmt) < 0) perror("setfmt");
    if (ioctl(fd, SNDCTL_DSP_CHANNELS, &ch) < 0) perror("channels");
    if (ioctl(fd, SNDCTL_DSP_SPEED, &rate) < 0) perror("speed");
    static int16_t buf[480 * 2];
    for (int blk = 0; blk < 20; blk++) {
        for (int i = 0; i < 480 * 2; i++) buf[i] = (int16_t)((blk * 7 + i) * 37);
        if (write(fd, buf, sizeof(buf)) != (ssize_t)sizeof(buf)) { perror("write"); return 2; }
    }
    ioctl(fd, SNDCTL_DSP_SYNC, 0);
    close(fd);
    printf("PLAY_OK\n");
    return 0;
}
'''
ok = False
try:
    vm = SshVM(WORK / "vm", DISK, KEY, mem_mib=4096, smp=4, ssh_port=11082, boot_timeout=600,
               cpu="Broadwell-v4,+hypervisor,+invtsc,pmu=off", disk_if="virtio", nic="e1000", snapshot=False)
    vm.start()
    vm.write(pathlib.Path(MODULE), "/tmp/evcore")
    rc, o = vm.run("cp /tmp/evcore /kernel/drv/amd64/evcore; chmod 755 /kernel/drv/amd64/evcore; "
                   "add_drv -i '\"pci1af4,1059.1af4.1100.1\"' evcore 2>&1; echo ADD_RC=$?; sync", timeout=120)
    print("ADD:", (o or "")[-300:], flush=True)
    try:
        vm.run("reboot", timeout=15)
    except Exception:
        pass
    time.sleep(10)
    try:
        vm.stop()
    except Exception:
        pass
    vm2 = SshVM(WORK / "vm2", DISK, KEY, mem_mib=4096, smp=4, ssh_port=11081, boot_timeout=600,
                cpu="Broadwell-v4,+hypervisor,+invtsc,pmu=off", disk_if="virtio", nic="e1000", snapshot=False)
    try:
        vm2.start()
        pfile = WORK / "p.c"
        pfile.write_text(src)
        vm2.write(pfile, "/tmp/p.c")
        rc, o = vm2.run("gcc -O2 -o /tmp/p /tmp/p.c && timeout 10 /tmp/p; echo RUN_RC=$?; "
                        "cat /dev/sndstat | head -10; dmesg | grep -iE 'evcore|snd' | tail -10", timeout=120)
        out = o or ""
        print(out[-2500:], flush=True)
        ok = ("evcore#0 Easy Hypervisor virtio-snd" in out and "PLAY_OK" in out
              and "RUN_RC=0" in out)
    finally:
        try:
            vm2.stop()
        except Exception:
            pass
finally:
    try:
        vm.stop()
    except Exception:
        pass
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
        ok = ok and nz > 100
print("ILLUMOS_SND_TEST", "PASS" if ok else "FAIL")
