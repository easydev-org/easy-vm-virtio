#!/usr/bin/env python3
"""illumos end-to-end test for the virtio-blk driver in the evcore shim.

Boots the OmniOS r151060 builder disk under QEMU q35 with an extra
virtio-blk-pci-non-transitional disk (1af4:1042), copies `evcore` into the guest,
registers `evcore` for the most specific compatible string
`pci1af4,1042.1af4.1100.1` (the stock `vioblk` driver only claims the generic
`pci1af4,1042,p` alias), and reboots so evcore binds the device on boot. Then
checks dmesg for the driver's BLK_TEST PASS line.

Env:
  QCOW2   illumos disk image (default /disks/easyfsmod/kbtest/il/omnios-r151060-build.qcow2)
  KEY     SSH key for the image (default /disks/easyfsmod/kbtest/il/omnios-r151060-build-host.id_rsa)
  MODULE  evcore driver binary (default ./evcore)
  CPU     QEMU CPU model (default Skylake-Client-v4)
  WORK    scratch dir (default /tmp/ilblk-test)
"""
import os, pathlib, shutil, subprocess, sys, time

QCOW2 = os.environ.get("QCOW2", "/disks/easyfsmod/kbtest/il/omnios-r151060-build.qcow2")
KEY = os.environ.get("KEY", "/disks/easyfsmod/kbtest/il/omnios-r151060-build-host.id_rsa")
MODULE = os.environ.get("MODULE", os.path.join(os.path.dirname(os.path.abspath(__file__)), "evcore"))
CPU = os.environ.get("CPU", "Skylake-Client-v4")
WORK = pathlib.Path(os.environ.get("WORK", "/tmp/ilblk-test"))
CONSOLE = str(WORK / "console.log")
SSH_PORT = int(os.environ.get("SSH_PORT", "11031"))


def main():
    WORK.mkdir(parents=True, exist_ok=True)
    vmwork = WORK / "vm"
    shutil.rmtree(vmwork, ignore_errors=True)
    vmwork.mkdir(parents=True)
    disk = WORK / "blk.raw"
    if not disk.exists():
        disk.write_bytes(b"\0" * (4 * 1024 * 1024))
    cmd = [
        "qemu-system-x86_64",
        "-machine", "q35,accel=kvm,vmport=off",
        "-cpu", CPU, "-smp", "2", "-m", "2048",
        "-serial", "file:%s" % CONSOLE, "-display", "none",
        "-drive", "file=%s,if=none,format=qcow2,snapshot=on,discard=unmap,detect-zeroes=unmap,id=osdisk" % QCOW2,
        "-device", "virtio-blk-pci,drive=osdisk,bootindex=0",
        "-drive", "file=%s,if=none,format=raw,id=blk0" % disk,
        "-device", "virtio-blk-pci-non-transitional,drive=blk0,bootindex=1",
        "-netdev", "user,id=net0,net=192.168.122.0/24,dhcpstart=192.168.122.10,ipv6=off,"
                   "hostfwd=tcp:127.0.0.1:%d-:22" % SSH_PORT,
        "-device", "e1000,netdev=net0",
        "-device", "virtio-rng-pci",
    ]
    proc = subprocess.Popen(cmd, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    ssh = ["ssh", "-o", "StrictHostKeyChecking=no", "-o", "UserKnownHostsFile=/dev/null",
           "-o", "ConnectTimeout=10", "-o", "LogLevel=ERROR", "-p", str(SSH_PORT),
           "-i", KEY, "root@127.0.0.1"]

    def sh(code, timeout=120):
        r = subprocess.run(ssh + ["sh -s"], input=code, capture_output=True, text=True, timeout=timeout)
        return r.returncode, (r.stdout or "") + (r.stderr or "")

    def wait_ssh(deadline_s=600):
        deadline = time.time() + deadline_s
        while time.time() < deadline:
            if proc.poll() is not None:
                raise SystemExit("qemu exited early %s" % proc.returncode)
            if subprocess.run(ssh + ["true"], capture_output=True).returncode == 0:
                return True
            time.sleep(3)
        return False

    ok = False
    try:
        if not wait_ssh():
            raise SystemExit("SSH did not come up")
        print("guest booted", flush=True)
        scp = ["scp", "-o", "StrictHostKeyChecking=no", "-o", "UserKnownHostsFile=/dev/null",
               "-o", "LogLevel=ERROR", "-P", str(SSH_PORT), "-i", KEY,
               MODULE, "root@127.0.0.1:/kernel/drv/amd64/evcore"]
        subprocess.run(scp, check=True, timeout=120)
        rc, o = sh("chmod 755 /kernel/drv/amd64/evcore; "
                   "add_drv -i '\"pci1af4,1042.1af4.1100.1\"' evcore 2>&1; echo ADD_RC=$?; sync", timeout=120)
        print(o[-2000:], flush=True)
        try:
            subprocess.run(ssh + ["reboot"], capture_output=True, timeout=15)
        except subprocess.TimeoutExpired:
            pass
        time.sleep(10)
        if not wait_ssh():
            raise SystemExit("SSH did not come back after reboot")
        print("guest rebooted", flush=True)
        rc, o = sh("sleep 2; dmesg | grep -iE 'evcore|BLK_TEST' | tail -20", timeout=60)
        print(o[-3000:], flush=True)
        ok = "BLK_TEST PASS" in o
    finally:
        proc.terminate()
        try: proc.wait(timeout=5)
        except Exception: proc.kill()
    print("ILLUMOS_BLK_TEST", "PASS" if ok else "FAIL", flush=True)
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
