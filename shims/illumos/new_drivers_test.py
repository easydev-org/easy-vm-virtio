#!/usr/bin/env python3
"""illumos new-driver self-tests (input/p9/scsi/gpu/snd), one VM boot per device.

Usage: new_drivers_test.py [input p9 scsi gpu snd]
Env:   QCOW2, KEY, MODULE (evcore binary), CPU
"""
import os, pathlib, shutil, subprocess, sys, time

HERE = pathlib.Path(__file__).resolve().parent
QCOW2 = os.environ.get("QCOW2", "/disks/easyfsmod/kbtest/il/omnios-r151060-build.qcow2")
KEY = os.environ.get("KEY", "/disks/easyfsmod/kbtest/il/omnios-r151060-build-host.id_rsa")
MODULE = os.environ.get("MODULE", "/tmp/il_evcore_new")
CPU = os.environ.get("CPU", "Skylake-Client-v4")
BASE_PORT = int(os.environ.get("SSH_PORT", "11040"))


def run(kind, port):
    WORK = pathlib.Path("/tmp/il_new_w_%s" % kind)
    shutil.rmtree(WORK, ignore_errors=True)
    WORK.mkdir(parents=True)
    share = WORK / "share"
    share.mkdir()
    (share / "hello.txt").write_text("hello from 9p host\n")
    blk = WORK / "scsi.raw"
    with open(blk, "wb") as f:
        f.truncate(4 * 1024 * 1024)
    testname = kind.upper()
    match = {"input": "pci1af4,1052.1af4.1100.1", "p9": "pci1af4,1049.1af4.1100.1",
             "scsi": "pci1af4,1048.1af4.1100.1", "gpu": "pci1af4,1050.1af4.1100.1",
             "snd": "pci1af4,1059.1af4.1100.1"}[kind]
    if kind == "input":
        extra = ["-device", "virtio-keyboard-pci,disable-legacy=on"]
    elif kind == "p9":
        extra = ["-fsdev", "local,path=%s,security_model=none,id=p9dev" % share,
                 "-device", "virtio-9p-pci-non-transitional,fsdev=p9dev,mount_tag=evtest"]
    elif kind == "scsi":
        extra = ["-device", "virtio-scsi-pci-non-transitional,id=scsi0",
                 "-drive", "file=%s,if=none,format=raw,id=sd0" % blk,
                 "-device", "scsi-hd,drive=sd0,bus=scsi0.0"]
    elif kind == "gpu":
        extra = ["-device", "virtio-gpu-pci,disable-legacy=on"]
    else:
        extra = ["-audiodev", "none,id=a0",
                 "-device", "virtio-sound-pci,audiodev=a0,disable-legacy=on"]
    con = str(WORK / "console.log")
    cmd = ["qemu-system-x86_64", "-machine", "q35,accel=kvm,vmport=off", "-cpu", CPU, "-smp", "2", "-m", "2048",
           "-serial", "file:%s" % con, "-display", "none",
           "-drive", "file=%s,if=none,format=qcow2,snapshot=on,discard=unmap,detect-zeroes=unmap,id=osdisk" % QCOW2,
           "-device", "virtio-blk-pci,drive=osdisk,bootindex=0",
           "-netdev", "user,id=net0,net=192.168.122.0/24,dhcpstart=192.168.122.10,ipv6=off,hostfwd=tcp:127.0.0.1:%d-:22" % port,
           "-device", "e1000,netdev=net0"] + extra
    proc = subprocess.Popen(cmd, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    ssh = ["ssh", "-o", "StrictHostKeyChecking=no", "-o", "UserKnownHostsFile=/dev/null",
           "-o", "ConnectTimeout=10", "-o", "LogLevel=ERROR", "-p", str(port), "-i", KEY, "root@127.0.0.1"]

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
               "-o", "LogLevel=ERROR", "-P", str(port), "-i", KEY, MODULE,
               "root@127.0.0.1:/kernel/drv/amd64/evcore"]
        subprocess.run(scp, check=True, timeout=120)
        rc, o = sh("chmod 755 /kernel/drv/amd64/evcore; add_drv -i '\"%s\"' evcore 2>&1; echo ADD_RC=$?; sync" % match,
                   timeout=120)
        print("ADD:", o[-300:], flush=True)
        try:
            subprocess.run(ssh + ["reboot"], capture_output=True, timeout=15)
        except subprocess.TimeoutExpired:
            pass
        time.sleep(10)
        if not wait_ssh():
            raise SystemExit("SSH did not come back")
        rc, o = sh("sleep 2; dmesg | grep -iE 'evcore|_TEST' | tail -20", timeout=60)
        print("=== %s\n%s" % (kind, o[-1500:]), flush=True)
        ok = ("%s_TEST PASS" % testname) in o
    finally:
        proc.terminate()
        try:
            proc.wait(timeout=5)
        except Exception:
            proc.kill()
    print("ILLUMOS_%s_TEST %s" % (testname, "PASS" if ok else "FAIL"), flush=True)
    return ok


if __name__ == "__main__":
    res = {}
    for i, k in enumerate(sys.argv[1:] or ["input", "p9", "scsi", "gpu", "snd"]):
        res[k] = run(k, BASE_PORT + i)
    print("SUMMARY", " ".join("%s=%s" % (k, "PASS" if v else "FAIL") for k, v in res.items()))
    sys.exit(0 if all(res.values()) else 1)
