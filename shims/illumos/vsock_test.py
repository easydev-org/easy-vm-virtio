#!/usr/bin/env python3
"""illumos virtio-vsock self-test using the bundled vhost-user backend."""
import os, pathlib, shutil, subprocess, sys, time

HERE = pathlib.Path(__file__).resolve().parent
QCOW2 = os.environ.get("QCOW2", "/disks/easyfsmod/kbtest/il/omnios-r151060-build.qcow2")
KEY = os.environ.get("KEY", "/disks/easyfsmod/kbtest/il/omnios-r151060-build-host.id_rsa")
MODULE = os.environ.get("MODULE", "/tmp/il_evcore_new")
CPU = os.environ.get("CPU", "Skylake-Client-v4")
PORT = int(os.environ.get("SSH_PORT", "11050"))
BACKEND = os.environ.get("EVCORE_VSOCK_BACKEND", str(HERE.parent / "linux-initramfs" / "vhost_user_vsock.py"))

WORK = pathlib.Path("/tmp/vsock_il_w")
shutil.rmtree(WORK, ignore_errors=True)
WORK.mkdir(parents=True)
sock = str(WORK / "vsock.sock")
backend = subprocess.Popen([sys.executable, BACKEND, sock],
                           stdout=open(WORK / "backend.log", "w"), stderr=subprocess.STDOUT)
time.sleep(1)
extra = ["-object", "memory-backend-memfd,id=mem,size=2048M,share=on",
         "-chardev", "socket,id=v0,path=%s,server=off" % sock,
         "-device", "vhost-user-vsock-pci-non-transitional,chardev=v0"]
con = str(WORK / "console.log")
cmd = ["qemu-system-x86_64", "-machine", "q35,accel=kvm,vmport=off,memory-backend=mem",
       "-cpu", CPU, "-smp", "2", "-m", "2048",
       "-serial", "file:%s" % con, "-display", "none",
       "-drive", "file=%s,if=none,format=qcow2,snapshot=on,discard=unmap,detect-zeroes=unmap,id=osdisk" % QCOW2,
       "-device", "virtio-blk-pci,drive=osdisk,bootindex=0",
       "-netdev", "user,id=net0,net=192.168.122.0/24,dhcpstart=192.168.122.10,ipv6=off,hostfwd=tcp:127.0.0.1:%d-:22" % PORT,
       "-device", "e1000,netdev=net0"] + extra
proc = subprocess.Popen(cmd, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
ssh = ["ssh", "-o", "StrictHostKeyChecking=no", "-o", "UserKnownHostsFile=/dev/null",
       "-o", "ConnectTimeout=10", "-o", "LogLevel=ERROR", "-p", str(PORT), "-i", KEY, "root@127.0.0.1"]


def sh(code, timeout=120):
    r = subprocess.run(ssh + ["sh -s"], input=code, capture_output=True, text=True, timeout=timeout)
    return r.returncode, (r.stdout or "") + (r.stderr or "")


def wait_ssh(deadline_s=600):
    deadline = time.time() + deadline_s
    while time.time() < deadline:
        if proc.poll() is not None:
            return False
        if subprocess.run(ssh + ["true"], capture_output=True).returncode == 0:
            return True
        time.sleep(3)
    return False


ok = False
try:
    if not wait_ssh():
        raise SystemExit("SSH did not come up")
    scp = ["scp", "-o", "StrictHostKeyChecking=no", "-o", "UserKnownHostsFile=/dev/null",
           "-o", "LogLevel=ERROR", "-P", str(PORT), "-i", KEY, MODULE,
           "root@127.0.0.1:/kernel/drv/amd64/evcore"]
    subprocess.run(scp, check=True, timeout=120)
    rc, o = sh("chmod 755 /kernel/drv/amd64/evcore; add_drv -i '\"pci1af4,1053.1af4.1100.1\"' evcore 2>&1; echo ADD_RC=$?; sync",
               timeout=120)
    print("ADD:", o[-300:], flush=True)
    try:
        subprocess.run(ssh + ["reboot"], capture_output=True, timeout=15)
    except subprocess.TimeoutExpired:
        pass
    time.sleep(10)
    if not wait_ssh():
        raise SystemExit("SSH did not come back")
    rc, o = sh("sleep 2; dmesg | grep -iE 'evcore|vsock|_TEST' | tail -30", timeout=60)
    print(o[-2000:], flush=True)
    ok = "VSOCK_TEST PASS" in o
finally:
    proc.terminate()
    try:
        proc.wait(timeout=5)
    except Exception:
        proc.kill()
    try:
        backend.terminate()
    except Exception:
        pass
print("ILLUMOS_VSOCK_TEST", "PASS" if ok else "FAIL")
sys.exit(0 if ok else 1)
