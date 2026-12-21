#!/usr/bin/env python3
"""DragonFly BSD end-to-end test for the virtio-blk driver in the evcore kmod shim.

Boots the FileOS DragonFly 6.4 disk under QEMU q35 with an extra virtio-blk-pci
(1af4:1042) disk, copies `evcore.ko` into the guest through the existing agent,
kldloads it, and checks dmesg for the driver's BLK_TEST PASS line.

Env:
  DISK   DragonFly raw disk to boot (default /tmp/cache/disk-dragonfly.raw)
  KO     evcore.ko to load (default ./evcore.ko)
  CPU    QEMU CPU model (default Skylake-Client-v4)
  WORK   scratch dir (default /tmp/evcore-df-blk-test)
"""
import os, pathlib, shutil, sys

DISK = os.environ.get("DISK", "/tmp/cache/disk-dragonfly.raw")
KO = os.environ.get("KO", os.path.join(os.path.dirname(os.path.abspath(__file__)), "evcore.ko"))
CPU = os.environ.get("CPU", "Skylake-Client-v4")
WORK = pathlib.Path(os.environ.get("WORK", "/tmp/evcore-df-blk-test"))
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
        hotplug_usb=True, usb_ctrl="usb-ehci", mem_mib=2048, smp=1, accel="kvm", cpu=CPU,
        ovmf_code="/usr/share/OVMF/OVMF_CODE_4M.fd",
        ovmf_vars="/usr/share/OVMF/OVMF_VARS_4M.fd",
        extra=["-drive", "file=%s,if=none,format=raw,id=blk0" % disk,
               "-device", "virtio-blk-pci-non-transitional,drive=blk0"])
    ok = False
    try:
        a.start(agent_timeout=180)
        print("guest booted", flush=True)
        rc, out = a.agent().exec("uname -a", timeout=30)
        print("uname:", out.strip(), flush=True)
        a.agent().write("/tmp/evcore.ko", pathlib.Path(KO).read_bytes())
        rc, out = a.agent().exec(
            "chmod 644 /tmp/evcore.ko; kldload /tmp/evcore.ko 2>&1; echo KLD_RC=$?; "
            "sleep 1; dmesg | grep -i evcore | tail -20",
            timeout=60)
        print("kldload output:\n%s" % out, flush=True)
        ok = "KLD_RC=0" in out and "BLK_TEST PASS" in out
    finally:
        try: a.stop()
        except Exception: pass
        if not ok and pathlib.Path(CONSOLE).exists():
            print("--- console tail ---")
            for l in pathlib.Path(CONSOLE).read_text(errors="replace").splitlines()[-20:]:
                print(l[:200])
    print("DRAGONFLY_BLK_TEST", "PASS" if ok else "FAIL", flush=True)
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
