#!/usr/bin/env python3
"""OpenBSD 8.0 end-to-end test for native virtio-snd (audio(4) + aucat).

Builds nothing; it needs an OpenBSD 8.0 builder VM (SSH) where the
evcore-enabled EASYFSMOD_MP kernel was produced by build-in-openbsd.sh.

Flow:
  1. boot the OpenBSD 8.0 builder image over SSH, install the freshly built
     kernel as /bsd (after packing shims/openbsd/evcore.c +
     shims/openbsd/virtio_core_kmod.o + shims/common/evcore_abi.h and running
     build-in-openbsd.sh inside the builder VM), write /etc/rc.local and
     /etc/boot.conf,
  2. boot the resulting disk under QEMU with
     `-audiodev wav -device virtio-sound-pci`, where /etc/rc.local waits for
     autoconf, kills sndiod, writes 1 MiB of random data to /root/t.raw and
     plays it with `aucat -i /root/t.raw -f rsnd/0` (and again with the
     default `rsnd/0` device),
  3. verify the serial log (`audio0 at evcore0`, `aucat` exit 0) and that the
     QEMU WAV sink contains non-silent samples.

Env:
  OB_BUILDER_IMAGE  OpenBSD 8.0 qcow2 builder image
                    (default /disks/work/val/ob-8.0.qcow2)
  OB_KEY            SSH key (default anyvm openbsd 8.0 host key)
  OB_BSD            prebuilt EASYFSMOD_MP kernel (skips the in-VM build)
  OB_SRC_TAR        tar with shims/openbsd and shims/common/evcore_abi.h
                    (default builds one from the repo)
  OB_SYS_TAR        OpenBSD 8.0 kernel source (default
                    /disks/easyfsmod/kbuild/openbsd/sys80.tar.gz)
  OB_CPU            QEMU CPU (default Broadwell-v4,+hypervisor,+invtsc,pmu=off)
"""
import os, pathlib, shutil, subprocess, sys, time, struct, tarfile

REPO = pathlib.Path(__file__).resolve().parents[2]
WORK = pathlib.Path(os.environ.get("OB_WORK", "/tmp/ob_snd_w"))
IMAGE = os.environ.get("OB_BUILDER_IMAGE", "/disks/work/val/ob-8.0.qcow2")
KEY = os.environ.get("OB_KEY",
    "/disks/easyfsmod/anyvm/openbsd/v2.1.1/openbsd-8.0-host.id_rsa")
SYS_TAR = os.environ.get("OB_SYS_TAR", "/disks/easyfsmod/kbuild/openbsd/sys80.tar.gz")
CPU = os.environ.get("OB_CPU", "Broadwell-v4,+hypervisor,+invtsc,pmu=off")

sys.path.insert(0, os.environ.get("FILEOS_PY", "/tmp/ef6"))
from fileos.builder.anyvmvm import SshVM

os.environ["EASYFSMOD_CPU"] = CPU

RC = """#!/bin/sh
echo RC_BEGIN
dmesg | grep -iE "evcore|audio|snd" | tail -20
pkill -9 sndiod 2>/dev/null
sleep 2
dd if=/dev/urandom of=/root/t.raw bs=4096 count=256 2>/dev/null
echo AUCAT_RSND
aucat -d -d -i /root/t.raw -f rsnd/0 2>&1
echo RS=$?
sleep 1
echo AUCAT_DEFAULT
aucat -d -d -i /root/t.raw 2>&1
echo DF=$?
echo CTL
audioctl -a -f /dev/audioctl0 2>&1 | head -12
echo RC_END
"""


def build_src_tar(path: pathlib.Path) -> pathlib.Path:
    with tarfile.open(path, "w") as tf:
        tf.add(REPO / "shims/openbsd", arcname="shims/openbsd")
        tf.add(REPO / "shims/common/evcore_abi.h",
               arcname="shims/common/evcore_abi.h")
    return path


def build_kernel(q: pathlib.Path, src_tar: pathlib.Path) -> pathlib.Path:
    vm = SshVM(WORK / "buildvm", q, KEY, mem_mib=4096, smp=6,
               ssh_port=int(os.environ.get("OB_BUILD_PORT", "11501")),
               boot_timeout=600, disk_if="virtio", nic="virtio-net-pci",
               snapshot=False)
    out = WORK / "bsd"
    try:
        vm.start()
        print("builder booted", flush=True)
        rc, o = vm.run("test -f /usr/src/sys/arch/amd64/conf/GENERIC && "
                       "echo SRC_YES || echo SRC_NO", timeout=60)
        if "SRC_YES" not in (o or ""):
            subprocess.run(["scp", "-o", "StrictHostKeyChecking=no",
                            "-o", "UserKnownHostsFile=/dev/null",
                            "-o", "LogLevel=ERROR", "-P", str(vm.ssh_port),
                            "-i", KEY, SYS_TAR,
                            "root@127.0.0.1:/tmp/sys80.tar.gz"],
                           check=True, timeout=1800)
            rc, o = vm.run("rm -rf /usr/src/sys && mkdir -p /usr/src && "
                           "tar xzf /tmp/sys80.tar.gz -C /usr/src", timeout=900)
            print("kernel source unpacked", flush=True)
        vm.write(src_tar, "/tmp/ob_src.tar")
        rc, o = vm.run(
            "rm -rf /tmp/evob && mkdir /tmp/evob && cd /tmp/evob && "
            "tar xf /tmp/ob_src.tar && "
            "cp shims/openbsd/virtio_core_kmod.o /tmp/virtio_core_kmod.o && "
            "cp shims/openbsd/evcore.c /tmp/evcore.c && "
            "cp shims/common/evcore_abi.h /tmp/evcore_abi.h && "
            "cp shims/openbsd/build-in-openbsd.sh /tmp/build-in-openbsd.sh",
            timeout=180)
        rc, o = vm.run(
            "sh /tmp/build-in-openbsd.sh /tmp/virtio_core_kmod.o /tmp/evcore.c "
            "/tmp/evcore_abi.h 2>&1 | tail -15", timeout=3600)
        if rc != 0:
            raise SystemExit("openbsd kernel build failed:\n" + (o or "")[-2000:])
        vm.read("/usr/obj/sys/arch/amd64/compile/EASYFSMOD_MP/bsd", out)
        return out
    finally:
        try:
            vm.stop()
        except Exception:
            pass


def main():
    shutil.rmtree(WORK, ignore_errors=True)
    WORK.mkdir(parents=True)
    q = WORK / "ob.qcow2"
    shutil.copy2(IMAGE, q)
    bsd = os.environ.get("OB_BSD")
    if bsd:
        bsd = pathlib.Path(bsd)
    else:
        src_tar = pathlib.Path(os.environ.get(
            "OB_SRC_TAR", str(WORK / "src.tar")))
        if "OB_SRC_TAR" not in os.environ:
            build_src_tar(src_tar)
        bsd = build_kernel(q, src_tar)
    print("using kernel", bsd, bsd.stat().st_size, flush=True)

    rcf = WORK / "rc.local"
    rcf.write_text(RC)
    rcf.chmod(0o755)
    vm = None
    for attempt in range(4):
        try:
            vm = SshVM(WORK / ("vm%d" % attempt), q, KEY, mem_mib=4096, smp=4,
                       ssh_port=int(os.environ.get("OB_INST_PORT", "11511")) + attempt,
                       boot_timeout=300, disk_if="virtio",
                       nic="virtio-net-pci", snapshot=False)
            vm.start()
            print("install boot ok", attempt, flush=True)
            vm.write(bsd, "/tmp/bsd_new")
            vm.write(rcf, "/tmp/rc.local")
            rc, o = vm.run(
                "cp /bsd /bsd.orig; cp /tmp/bsd_new /bsd; chmod 755 /bsd; "
                "cp /tmp/rc.local /etc/rc.local; chmod 755 /etc/rc.local; "
                "printf 'set tty com0\\nset console com0\\nboot sd0a:/bsd\\n' "
                "> /etc/boot.conf; sync; echo OK; sleep 1; shutdown -p now",
                timeout=180)
            print("installed", rc, (o or "")[-100:], flush=True)
            break
        except Exception as e:
            print("install attempt failed", attempt, str(e)[-120:], flush=True)
            try:
                if vm:
                    vm.stop()
            except Exception:
                pass
            vm = None
    if vm is None:
        raise SystemExit("could not boot the builder image for install")
    time.sleep(5)

    q2 = WORK / "run.qcow2"
    shutil.copy2(q, q2)
    ser = WORK / "serial.log"
    wav = WORK / "snd.wav"
    p = subprocess.Popen(
        ["qemu-system-x86_64", "-nographic", "-machine",
         "pc,accel=kvm,hpet=off,smm=off,graphics=on,vmport=off,usb=on",
         "-cpu", CPU, "-smp", "2", "-m", "2048",
         "-serial", "file:%s" % ser,
         "-drive", "file=%s,if=none,format=qcow2,id=disk0,snapshot=off" % q2,
         "-device", "ich9-ahci,id=ahci0",
         "-device", "ide-hd,bus=ahci0.0,drive=disk0",
         "-audiodev", "wav,id=a0,path=%s" % wav,
         "-device", "virtio-sound-pci,audiodev=a0,disable-legacy=on"],
        stdout=subprocess.DEVNULL, stderr=open(str(WORK / "qemu.err"), "wb"))
    try:
        dl = time.time() + 300
        while time.time() < dl:
            t = ser.read_text(errors="replace") if ser.exists() else ""
            if "RC_END" in t or "panic" in t or "kernel trap" in t:
                break
            time.sleep(2)
        time.sleep(3)
    finally:
        p.terminate()
        try:
            p.wait(5)
        except Exception:
            p.kill()
    time.sleep(2)
    t = ser.read_text(errors="replace") if ser.exists() else ""
    i = t.find("RC_BEGIN")
    print(t[i:i + 3000] if i >= 0 else t[-1500:])
    nz = 0
    if wav.exists():
        raw = wav.read_bytes()
        off = raw.find(b"data"); fmt = raw.find(b"fmt ")
        if fmt >= 0 and off >= 0:
            tag, ch, rate = struct.unpack_from("<HHI", raw, fmt + 8)
            bits = struct.unpack_from("<H", raw, fmt + 22)[0]
            pay = raw[off + 8:]
            vals = struct.unpack("<" + "h" * (len(pay) // 2), pay) if bits == 16 else ()
            nz = sum(1 for x in vals if x)
            print("WAV", len(raw), "fmt", fmt, "data", off)
            print("WAV ch", ch, "rate", rate, "bits", bits,
                  "bytes", len(pay), "nz", nz)
    ok = ("audio0 at evcore0" in t and "RS=0" in t and "DF=0" in t
          and "RC_END" in t and nz > 1000)
    print("OPENBSD_SND_TEST", "PASS" if ok else "FAIL")
    raise SystemExit(0 if ok else 1)


if __name__ == "__main__":
    main()
