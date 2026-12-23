#!/usr/bin/env python3
"""QEMU q35 test for the virtio-vsock driver in the Linux initramfs shim.

There is no /dev/vhost-vsock in most containers, so this test starts the bundled
`vhost_user_vsock.py` backend (a minimal vhost-user vsock peer that answers
STREAM REQUEST with RESPONSE and echoes RW payloads) and attaches QEMU's
`vhost-user-vsock-pci-non-transitional` device to it.  The guest selftest
connects to host port 1234, sends "evcore-vsock-hello" and expects the echo
(`SHIM: VSOCK_TEST PASS`).
"""
import os, pathlib, subprocess, sys, time

KERNEL = os.environ.get("KERNEL", "/tmp/blktest/linux-microvm-bzImage")
INITRD = os.environ.get("INITRD", os.path.join(os.path.dirname(os.path.abspath(__file__)), "initrd.cpio.gz"))
CPU = os.environ.get("CPU", "Skylake-Client-v4")
WORK = pathlib.Path(os.environ.get("WORK", "/tmp/linux-vsock-test"))
HERE = pathlib.Path(os.path.dirname(os.path.abspath(__file__)))


def main():
    WORK.mkdir(parents=True, exist_ok=True)
    sock = WORK / "vsock.sock"
    con = WORK / "vsock.log"
    con.unlink(missing_ok=True)
    backend = subprocess.Popen([sys.executable, str(HERE / "vhost_user_vsock.py"), str(sock)],
                               stdout=open(WORK / "backend.log", "w"), stderr=subprocess.STDOUT)
    time.sleep(0.8)
    cmd = ["qemu-system-x86_64", "-machine", "q35,accel=kvm,vmport=off,memory-backend=mem",
           "-cpu", CPU, "-object", "memory-backend-memfd,id=mem,size=1024M,share=on",
           "-smp", "1", "-m", "1024", "-display", "none", "-no-reboot",
           "-serial", "file:%s" % con, "-kernel", KERNEL, "-initrd", INITRD,
           "-append", "console=ttyS0 rdinit=/init panic=-1 pci=1 vsock=1 initcall_blacklist=virtio_pci_driver",
           "-chardev", "socket,id=v0,path=%s,server=off" % sock,
           "-device", "vhost-user-vsock-pci-non-transitional,chardev=v0"]
    try:
        subprocess.run(cmd, timeout=60)
    except subprocess.TimeoutExpired:
        pass
    backend.terminate()
    try:
        backend.wait(3)
    except Exception:
        backend.kill()
    text = con.read_text(errors="replace") if con.exists() else ""
    for l in [l for l in text.splitlines() if "SHIM" in l][-10:]:
        print(l[:220])
    ok = "VSOCK_TEST PASS" in text
    print("LINUX_VSOCK_TEST", "PASS" if ok else "FAIL", flush=True)
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
