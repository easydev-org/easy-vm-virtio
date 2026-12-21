#!/usr/bin/env python3
"""Solaris 11.4 end-to-end test for the virtio-balloon driver in the evcore shim.

Boots the FileOS Solaris 11.4 disk under QEMU q35 with an extra
virtio-balloon-pci-non-transitional device (1af4:1045), copies `evcore` into the guest
through the existing agent and loads it with add_drv. The module's `_init` walks the
devinfo tree for the 1af4:1042 function (which the stock `vtioblk` driver owns) and
exercises it directly through the Rust core; the test checks the console for the
driver's BALLOON_TEST PASS line.

Env:
  DISK    Solaris raw disk (default /tmp/disk-solaris-pub.raw)
  MODULE  evcore driver binary (default ./evcore)
  CPU     QEMU CPU model (default Skylake-Client-v4)
  WORK    scratch dir (default /tmp/solballoon-test)
"""
import os, pathlib, shutil, sys, time

DISK = os.environ.get("DISK", "/tmp/disk-solaris-pub.raw")
MODULE = os.environ.get("MODULE", os.path.join(os.path.dirname(os.path.abspath(__file__)), "evcore"))
CPU = os.environ.get("CPU", "Skylake-Client-v4")
WORK = pathlib.Path(os.environ.get("WORK", "/tmp/solballoon-test"))
CONSOLE = str(WORK / "vm" / "console.log")


def main():
    WORK.mkdir(parents=True, exist_ok=True)
    sys.path.insert(0, os.environ.get("FILEOS_PY", "/root/easy-vm-filemod"))
    from fileos.launch import Appliance

    vmwork = WORK / "vm"
    shutil.rmtree(vmwork, ignore_errors=True)
    vmwork.mkdir(parents=True)
    a = Appliance(
        vmwork, kernel=None, appliance_disk=DISK, target=None,
        machine="q35,accel=kvm,vmport=off", boot_mode="firmware",
        hotplug_usb=True, usb_ctrl="usb-ehci", nic="e1000",
        mem_mib=2048, smp=1, accel="kvm", cpu=CPU,
        ovmf_code="/usr/share/OVMF/OVMF_CODE_4M.fd",
        ovmf_vars="/usr/share/OVMF/OVMF_VARS_4M.fd",
        extra=["-device", "virtio-balloon-pci-non-transitional"])
    ok = False
    try:
        a.start(agent_timeout=240)
        print("guest booted", flush=True)
        ag = a.agent()
        ag.write("/kernel/drv/amd64/evcore", pathlib.Path(MODULE).read_bytes())
        ag.exec("chmod 755 /kernel/drv/amd64/evcore", timeout=30)
        try:
            ag.exec("/usr/sbin/add_drv -v -i '\"pci1af4,1045.1af4.1100.1\"' evcore 2>&1; "
                    "/usr/sbin/devfsadm -i evcore 2>&1", timeout=120)
        except Exception as e:
            print("add_drv/devfsadm exception:", e, flush=True)
        deadline = time.time() + 60
        while time.time() < deadline:
            time.sleep(2)
            txt = pathlib.Path(CONSOLE).read_text(errors="replace") if pathlib.Path(CONSOLE).exists() else ""
            if "BALLOON_TEST PASS" in txt or "BALLOON_TEST FAIL" in txt:
                break
        txt = pathlib.Path(CONSOLE).read_text(errors="replace") if pathlib.Path(CONSOLE).exists() else ""
        for l in txt.splitlines():
            if "evcore" in l and ("balloon" in l or "BALLOON_TEST" in l or "BAR" in l):
                print(l[:200], flush=True)
        ok = "BALLOON_TEST PASS" in txt
    finally:
        try: a.stop()
        except Exception: pass
    print("SOLARIS_BALLOON_TEST", "PASS" if ok else "FAIL", flush=True)
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
