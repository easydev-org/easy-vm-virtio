#!/usr/bin/env python3
"""QEMU q35 tests for the newer virtio drivers in the Linux initramfs shim:
virtio-input, virtio-gpu (2D) and virtio-snd.

virtio-9p / virtio-scsi / virtio-vsock were removed from virtio-core (EVRP FS_* and evio-channel
replace them), so they are no longer tested here.

Each device is attached modern non-transitional (or with disable-legacy=on) and the guest
selftest is selected with a kernel command line flag (input=1, gpu=1, snd=1).
"""
import os, pathlib, subprocess, sys

ACCEL = os.environ.get("ACCEL", "kvm")
WORK = os.environ.get("WORK", "/tmp/virtio_test")

KERNEL = os.environ.get("KERNEL", os.path.join(WORK, "linux-microvm-bzImage"))
INITRD = os.environ.get("INITRD", os.path.join(os.path.dirname(os.path.abspath(__file__)), "initrd.cpio.gz"))
CPU = os.environ.get("CPU", "Skylake-Client-v4")
WORK = pathlib.Path(os.environ.get("WORK", os.path.join(WORK, "linux-new-drivers-test")))


def run(name, extra, cmdline, timeout=90):
    WORK.mkdir(parents=True, exist_ok=True)
    con = WORK / (name + ".log")
    con.unlink(missing_ok=True)
    cmd = ["qemu-system-x86_64", "-machine", "q35,accel=%s,vmport=off" % ACCEL, "-cpu", CPU,
           "-smp", "1", "-m", "1024", "-display", "none", "-no-reboot",
           "-serial", "file:%s" % con, "-kernel", KERNEL, "-initrd", INITRD,
           "-append", "console=ttyS0 rdinit=/init panic=-1 pci=1 %s initcall_blacklist=virtio_pci_driver" % cmdline]
    cmd += extra
    try:
        subprocess.run(cmd, timeout=timeout)
    except subprocess.TimeoutExpired:
        pass
    text = con.read_text(errors="replace") if con.exists() else ""
    lines = [l for l in text.splitlines() if "SHIM" in l]
    for l in lines[-8:]:
        print("  ", l[:220])
    ok = any(("%s_TEST PASS" % name.upper()) in l for l in lines)
    print("LINUX_%s_TEST %s" % (name.upper(), "PASS" if ok else "FAIL"), flush=True)
    return ok


def main():
    res = {}
    res["input"] = run("input", ["-device", "virtio-keyboard-pci,disable-legacy=on"], "input=1")
    res["gpu"] = run("gpu", ["-device", "virtio-gpu-pci,disable-legacy=on"], "gpu=1")
    res["snd"] = run("snd", ["-audiodev", "none,id=a0",
                             "-device", "virtio-sound-pci,audiodev=a0,disable-legacy=on"], "snd=1")
    print("SUMMARY", " ".join("%s=%s" % (k, "PASS" if v else "FAIL") for k, v in res.items()))
    return 0 if all(res.values()) else 1


if __name__ == "__main__":
    sys.exit(main())
