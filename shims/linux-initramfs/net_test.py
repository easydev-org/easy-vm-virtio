#!/usr/bin/env python3
"""QEMU q35 test for the virtio-net driver in the Linux initramfs shim.

Boots the Linux microvm kernel with a virtio-net-pci-non-transitional device (1af4:1041) on a
user-mode netdev and checks the guest's SHIM console lines for MAC/link discovery and a real
Ethernet frame transmit on transmitq1 (SHIM: NET_TEST PASS).
"""
import os, pathlib, subprocess, sys

ACCEL = os.environ.get("ACCEL", "kvm")
WORK = os.environ.get("WORK", "/tmp/virtio_test")

KERNEL = os.environ.get("KERNEL", os.path.join(WORK, "linux-microvm-bzImage"))
INITRD = os.environ.get("INITRD", os.path.join(os.path.dirname(os.path.abspath(__file__)), "initrd.cpio.gz"))
CONSOLE = os.environ.get("CONSOLE", os.path.join(WORK, "net_console.log"))
CPU = os.environ.get("CPU", "Skylake-Client-v4")


def main():
    pathlib.Path(CONSOLE).unlink(missing_ok=True)
    cmd = [
        "qemu-system-x86_64",
        "-machine", "q35,accel=%s,vmport=off" % ACCEL,
        "-cpu", CPU, "-smp", "1", "-m", "512",
        "-display", "none", "-no-reboot",
        "-serial", "file:%s" % CONSOLE,
        "-kernel", KERNEL, "-initrd", INITRD,
        "-append", "console=ttyS0 rdinit=/init panic=-1 pci=1 net=1 initcall_blacklist=virtio_pci_driver",
        "-netdev", "user,id=net0,net=192.168.122.0/24,ipv6=off",
        "-device", "virtio-net-pci-non-transitional,netdev=net0",
    ]
    subprocess.run(cmd, timeout=60)
    text = pathlib.Path(CONSOLE).read_text(errors="replace") if pathlib.Path(CONSOLE).exists() else ""
    lines = [l for l in text.splitlines() if "SHIM" in l]
    for l in lines[-20:]:
        print(l[:200], flush=True)
    ok = any("NET_TEST PASS" in l for l in lines)
    if not ok:
        print("--- console tail ---")
        for l in text.splitlines()[-30:]:
            print(l[:200])
    print("LINUX_NET_TEST", "PASS" if ok else "FAIL", flush=True)
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
