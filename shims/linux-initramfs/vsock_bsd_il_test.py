#!/usr/bin/env python3
"""virtio-vsock self-test for the kernel shims (FreeBSD / NetBSD / OpenBSD /
DragonFly / illumos) using the bundled vhost-user backend.

Usage: vsock_<os>_test.py  (sibling shim scripts select the OS by name)
"""
import os, pathlib, shutil, subprocess, sys, time
sys.path.insert(0, os.environ.get("FILEOS_PY", "/root/ef6"))
from fileos.launch import Appliance

HERE = pathlib.Path(__file__).resolve().parent
BACKEND = HERE / "vhost_user_vsock.py"


def run_os(kind):
    if kind == "freebsd":
        DISK, KO, path = "/tmp/cache/disk-freebsd.raw", "/tmp/evcore_fb_new.ko", "/tmp/evcore.ko"
        mcmd = "chmod 644 /tmp/evcore.ko; kldload /tmp/evcore.ko 2>&1; echo KLD_RC=$?; "
    elif kind == "netbsd":
        DISK, KO, path = "/tmp/cache/disk-netbsd.raw", "/tmp/evcore.kmod", "/tmp/evcore.kmod"
        mcmd = "chmod 644 /tmp/evcore.kmod; modload /tmp/evcore.kmod 2>&1; echo MOD_RC=$?; "
    elif kind == "dragonfly":
        DISK, KO, path = "/tmp/cache/disk-dragonfly.raw", "/tmp/df_evcore_new.ko", "/tmp/evcore.ko"
        mcmd = "chmod 644 /tmp/evcore.ko; kldload /tmp/evcore.ko 2>&1; echo KLD_RC=$?; "
    else:
        DISK, KO, path = "/tmp/openbsd-new.raw", None, None
        mcmd = None
    WORK = pathlib.Path("/tmp/vsock_%s_w" % kind)
    shutil.rmtree(WORK, ignore_errors=True)
    WORK.mkdir(parents=True)
    sock = str(WORK / "vsock.sock")
    backend = subprocess.Popen([sys.executable, str(BACKEND), sock],
                               stdout=open(WORK / "backend.log", "w"),
                               stderr=subprocess.STDOUT)
    time.sleep(1)
    extra = [
        "-object", "memory-backend-memfd,id=mem,size=2048M,share=on",
        "-chardev", "socket,id=v0,path=%s,server=off" % sock,
        "-device", "vhost-user-vsock-pci-non-transitional,chardev=v0",
    ]
    a = Appliance(WORK / "vm", kernel=None, appliance_disk=DISK, target=None,
                  machine="q35,accel=kvm,vmport=off,memory-backend=mem", boot_mode="firmware",
                  hotplug_usb=True, usb_ctrl="qemu-xhci", mem_mib=2048, smp=1, accel="kvm",
                  cpu="Skylake-Client-v4", ovmf_code="/usr/share/OVMF/OVMF_CODE_4M.fd",
                  ovmf_vars="/usr/share/OVMF/OVMF_VARS_4M.fd", extra=extra)
    ok = False
    try:
        a.start(agent_timeout=240)
        if KO:
            a.agent().write(path, pathlib.Path(KO).read_bytes())
            cmd = mcmd + "sleep 3; dmesg > /tmp/dm.txt; grep -iE 'evcore|VSOCK' /tmp/dm.txt | tail -30"
        else:
            cmd = "dmesg | grep -iE 'evcore|vsock' | tail -20"
        rc, out = a.agent().exec(cmd, timeout=90)
        print(out, flush=True)
        ok = "VSOCK_TEST PASS" in out
    finally:
        try:
            a.stop()
        except Exception:
            pass
        try:
            backend.terminate()
        except Exception:
            pass
    print("%s_VSOCK_TEST %s" % (kind.upper(), "PASS" if ok else "FAIL"))
    return ok


if __name__ == "__main__":
    kind = sys.argv[1] if len(sys.argv) > 1 else "freebsd"
    sys.exit(0 if run_os(kind) else 1)
