#!/usr/bin/env python3
"""Haiku new-driver self-test (input/p9/scsi/gpu/snd) in one QEMU boot.

The Haiku image ships `virtio_scsi.disabled` under both `kernel/boot/` and
`kernel/busses/scsi/`; Haiku's boot loader still loads them and they claim the
virtio-scsi PCI function, hanging the boot.  This script removes those two
files (and installs evcore) in a first boot, then boots with all new scratch
devices attached and reads /dev/evcore.
"""
import os, pathlib, shutil, socket, subprocess, sys, time
sys.path.insert(0, os.environ.get("FILEOS_PY", "/root/ef6"))
from fileos.agent import ReverseAgentServer

WORK = pathlib.Path(os.environ.get("HAIKU_WORK", "/tmp/haiku_new_w"))
RPC_PORT = int(os.environ.get("HAIKU_AGENT_PORT", "47590"))
IMAGE = os.environ.get("HAIKU_IMAGE", "/tmp/haiku_new.raw.zst")
EVCORE = os.environ.get("HAIKU_EVCORE", "/tmp/haiku_evcore_new")


def main():
    shutil.rmtree(WORK, ignore_errors=True)
    WORK.mkdir(parents=True)
    disk = WORK / "disk.raw"
    subprocess.run(["zstd", "-d", "-q", "-f", IMAGE, "-o", str(disk)], check=True)
    srv = ReverseAgentServer(RPC_PORT).start()
    share = WORK / "share"
    share.mkdir()
    (share / "hello.txt").write_text("hello from 9p host\n")
    blk = WORK / "scsi.raw"
    with open(blk, "wb") as f:
        f.truncate(4 * 1024 * 1024)
    p = None

    def run(extra, tag, timeout=200):
        nonlocal p
        qmp = str(WORK / ("qmp_%s.sock" % tag))
        cmd = ["qemu-system-x86_64", "-machine", "q35,accel=kvm,vmport=off", "-cpu", "Skylake-Client-v4",
               "-smp", "2", "-m", "2048", "-display", "none",
               "-serial", "file:%s" % (WORK / ("serial_%s.log" % tag)),
               "-qmp", "unix:%s,server=on,wait=off" % qmp,
               "-drive", "file=%s,if=none,format=raw,id=target" % disk,
               "-device", "ide-hd,drive=target,bus=ide.0,bootindex=0",
               "-netdev", "user,id=agentnet", "-device", "e1000,netdev=agentnet"] + extra
        p = subprocess.Popen(cmd, stdout=subprocess.DEVNULL,
                             stderr=open(WORK / ("err_%s" % tag), "w"))
        for _ in range(150):
            if os.path.exists(qmp):
                break
            time.sleep(0.1)
        q = socket.socket(socket.AF_UNIX)
        q.connect(qmp)
        qf = q.makefile("rwb")
        qf.readline()
        qf.write(b'{"execute":"qmp_capabilities"}\n')
        qf.flush()
        qf.readline()
        deadline = time.time() + timeout
        sent = 0
        last = 0
        while time.time() < deadline:
            if srv.conn is not None and srv.healthz():
                return True
            if sent < 30 and time.time() - last > 1.0:
                try:
                    qf.write(b'{"execute":"send-key","arguments":{"keys":[{"type":"qcode","data":"ret"}]}}\n')
                    qf.flush()
                    qf.readline()
                except Exception:
                    pass
                sent += 1
                last = time.time()
            time.sleep(0.5)
        return False

    ok = False
    try:
        if not run([], "boot1"):
            raise SystemExit("no agent (boot1)")
        a = srv.agent()
        a.write("/boot/system/add-ons/kernel/drivers/bin/evcore", pathlib.Path(EVCORE).read_bytes())
        rc, o = a.exec("chmod 755 /boot/system/add-ons/kernel/drivers/bin/evcore; "
                       "rm -f /boot/system/add-ons/kernel/boot/virtio_scsi.disabled "
                       "/boot/system/add-ons/kernel/busses/scsi/virtio_scsi.disabled; sync", timeout=30)
        print("installed:", o[-300:], flush=True)
        try:
            p.kill()
        except Exception:
            pass
        time.sleep(3)
        srv.conn = None
        srv._agent = None
        if not run([
            "-device", "virtio-keyboard-pci,disable-legacy=on",
            "-fsdev", "local,path=%s,security_model=none,id=p9dev" % share,
            "-device", "virtio-9p-pci-non-transitional,fsdev=p9dev,mount_tag=evtest",
            "-device", "virtio-scsi-pci-non-transitional,id=scsi0",
            "-drive", "file=%s,if=none,format=raw,id=sd0" % blk,
            "-device", "scsi-hd,drive=sd0,bus=scsi0.0",
            "-device", "virtio-gpu-pci,disable-legacy=on",
            "-audiodev", "none,id=a0",
            "-device", "virtio-sound-pci,audiodev=a0,disable-legacy=on",
        ], "boot2", timeout=300):
            raise SystemExit("no agent (boot2)")
        a = srv.agent()
        rc, o = a.exec("cat /dev/evcore", timeout=40)
        print(o[-3000:], flush=True)
        ok = all(("%s_TEST PASS" % n) in o for n in ["INPUT", "P9", "SCSI", "GPU", "SND"])
    finally:
        try:
            p.kill()
        except Exception:
            pass
        try:
            srv.close()
        except Exception:
            pass
    print("HAIKU_NEW_TEST", "PASS" if ok else "FAIL")
    return ok


if __name__ == "__main__":
    sys.exit(0 if main() else 1)
