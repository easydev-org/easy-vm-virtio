#!/usr/bin/env python3
"""FreeBSD end-to-end test for the virtio-blk driver in the evcore.ko shim.

Boots the FileOS FreeBSD 15.2 disk under QEMU q35 with an extra virtio-blk-pci-non-transitional
disk (1af4:1042), copies `evcore.ko` into the guest through the agent, kldloads it, and checks
dmesg for the BLK_TEST PASS line produced by the driver's capacity/read/write/flush/readback
self-test.

Env:
  DISK   FreeBSD raw disk to boot (default /tmp/cache/disk-freebsd.raw)
  KO     evcore.ko to load (default ./evcore.ko)
  CPU    QEMU CPU model (default Skylake-Client-v4)
  WORK   scratch dir (default /tmp/evcore-fb-blk-test)
"""
import os, pathlib, shutil, sys

DISK = os.environ.get("DISK", "/tmp/cache/disk-freebsd.raw")
KO = os.environ.get("KO", os.path.join(os.path.dirname(os.path.abspath(__file__)), "evcore.ko"))
CPU = os.environ.get("CPU", "Skylake-Client-v4")
WORK = pathlib.Path(os.environ.get("WORK", "/tmp/evcore-fb-blk-test"))


def main():
    sys.path.insert(0, os.environ.get("FILEOS_PY", "/root/easy-vm-filemod"))
    from fileos.launch import Appliance

    WORK.mkdir(parents=True, exist_ok=True)
    vmwork = WORK / "vm"
    shutil.rmtree(vmwork, ignore_errors=True)
    vmwork.mkdir(parents=True)
    blkdisk = WORK / "blk.raw"
    if not blkdisk.exists():
        blkdisk.write_bytes(b"\0" * (4 * 1024 * 1024))
    a = Appliance(
        vmwork, kernel=None, appliance_disk=DISK, target=None,
        machine="q35,accel=kvm,vmport=off", boot_mode="firmware",
        hotplug_usb=True, usb_ctrl="qemu-xhci",
        mem_mib=2048, smp=1, accel="kvm", cpu=CPU,
        ovmf_code="/usr/share/OVMF/OVMF_CODE_4M.fd",
        ovmf_vars="/usr/share/OVMF/OVMF_VARS_4M.fd",
        extra=["-drive", "file=%s,if=none,format=raw,id=blk0" % blkdisk,
               "-device", "virtio-blk-pci-non-transitional,drive=blk0"],
    )
    ok = False
    try:
        a.start(agent_timeout=180)
        print("guest booted", flush=True)
        a.agent().write("/tmp/evcore.ko", pathlib.Path(KO).read_bytes())
        rc, out = a.agent().exec(
            "chmod 644 /tmp/evcore.ko; kldload /tmp/evcore.ko 2>&1; echo KLD_RC=$?; "
            "sleep 2; dmesg | grep -i evcore | tail -30",
            timeout=60)
        print("kldload output:\n%s" % out, flush=True)
        ok = "BLK_TEST PASS" in out
    finally:
        try: a.stop()
        except Exception: pass
    print("FREEBSD_BLK_TEST", "PASS" if ok else "FAIL", flush=True)
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
