#!/usr/bin/env python3
"""OpenBSD end-to-end test for the virtio-blk driver in the built-in evcore shim.

OpenBSD has no loadable kernel module framework, so `evcore.c` + `virtio_core_kmod.o` are
linked into the EASYFSMOD_MP kernel (see Makefile). Boot the resulting FileOS OpenBSD 8.0 disk
under QEMU q35 with an extra virtio-blk-pci-non-transitional disk (1af4:1042) and check dmesg
for the driver's BLK_TEST PASS line.

Env:
  DISK   OpenBSD raw disk with the evcore-enabled kernel (default /tmp/cache/disk-openbsd.raw)
  CPU    QEMU CPU model (default Skylake-Client-v4)
  WORK   scratch dir (default /tmp/evcore-ob-blk-test)
"""
import os, pathlib, shutil, sys

DISK = os.environ.get("DISK", "/tmp/cache/disk-openbsd.raw")
CPU = os.environ.get("CPU", "Skylake-Client-v4")
WORK = pathlib.Path(os.environ.get("WORK", "/tmp/evcore-ob-blk-test"))
CONSOLE = str(WORK / "console.log")


def main():
    WORK.mkdir(parents=True, exist_ok=True)
    disk = WORK / "blk.raw"
    if not disk.exists():
        disk.write_bytes(b"\0" * (4 * 1024 * 1024))

    sys.path.insert(0, os.environ.get("FILEOS_PY", "/root/easy-vm-filemod"))
    from fileos.launch import Appliance

    vmwork = WORK / "vm"
    shutil.rmtree(vmwork, ignore_errors=True)
    vmwork.mkdir(parents=True)
    a = Appliance(
        vmwork, kernel=None, appliance_disk=DISK, target=None,
        machine="q35,accel=kvm,vmport=off", boot_mode="firmware",
        hotplug_usb=True, usb_ctrl="qemu-xhci", mem_mib=2048, smp=1, accel="kvm", cpu=CPU,
        ovmf_code="/usr/share/OVMF/OVMF_CODE_4M.fd",
        ovmf_vars="/usr/share/OVMF/OVMF_VARS_4M.fd",
        extra=["-drive", "file=%s,if=none,format=raw,id=blk0" % disk,
               "-device", "virtio-blk-pci-non-transitional,drive=blk0"])
    ok = False
    try:
        a.start(agent_timeout=180)
        print("guest booted", flush=True)
        rc, out = a.agent().exec("uname -a; dmesg | grep -i evcore | tail -20", timeout=30)
        print("guest:", out.strip(), flush=True)
        ok = "BLK_TEST PASS" in out
    finally:
        try: a.stop()
        except Exception: pass
        if not ok and pathlib.Path(CONSOLE).exists():
            print("--- console tail ---")
            for l in pathlib.Path(CONSOLE).read_text(errors="replace").splitlines()[-20:]:
                print(l[:200])
    print("OPENBSD_BLK_TEST", "PASS" if ok else "FAIL", flush=True)
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
