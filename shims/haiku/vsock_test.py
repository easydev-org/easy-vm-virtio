#!/usr/bin/env python3
"""Haiku virtio-vsock self-test using the bundled vhost-user backend."""
import os, pathlib, shutil, socket, subprocess, sys, time
sys.path.insert(0, os.environ.get("FILEOS_PY", "/root/ef6"))
from fileos.agent import ReverseAgentServer

HERE = pathlib.Path(__file__).resolve().parent
WORK = pathlib.Path(os.environ.get("HAIKU_WORK", "/tmp/haiku_vsock_w"))
RPC_PORT = int(os.environ.get("HAIKU_AGENT_PORT", "47590"))
IMAGE = os.environ.get("HAIKU_IMAGE", "/tmp/haiku_new.raw.zst")
EVCORE = os.environ.get("HAIKU_EVCORE", "/tmp/haiku_evcore_new")


def main():
    shutil.rmtree(WORK, ignore_errors=True)
    WORK.mkdir(parents=True)
    disk = WORK / "disk.raw"
    subprocess.run(["zstd", "-d", "-q", "-f", IMAGE, "-o", str(disk)], check=True)
    srv = ReverseAgentServer(RPC_PORT).start()
    sock = str(WORK / "vsock.sock")
    backend = subprocess.Popen([sys.executable, str(HERE.parent / "linux-initramfs" / "vhost_user_vsock.py"), sock],
                               stdout=open(WORK / "backend.log", "w"), stderr=subprocess.STDOUT)
    time.sleep(1)
    p = None

    def run(extra, tag, timeout=200):
        nonlocal p
        qmp = str(WORK / ("qmp_%s.sock" % tag))
        cmd = ["qemu-system-x86_64", "-machine", "q35,accel=kvm,vmport=off,memory-backend=mem",
               "-cpu", "Skylake-Client-v4",
               "-object", "memory-backend-memfd,id=mem,size=2048M,share=on",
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
        a.exec("chmod 755 /boot/system/add-ons/kernel/drivers/bin/evcore; "
               "rm -f /boot/system/add-ons/kernel/boot/virtio_scsi.disabled "
               "/boot/system/add-ons/kernel/busses/scsi/virtio_scsi.disabled; sync", timeout=30)
        try:
            p.kill()
        except Exception:
            pass
        time.sleep(3)
        srv.conn = None
        srv._agent = None
        if not run([
            "-chardev", "socket,id=v0,path=%s,server=off" % sock,
            "-device", "vhost-user-vsock-pci-non-transitional,chardev=v0",
            "-device", "virtio-keyboard-pci,disable-legacy=on",
        ], "boot2", timeout=260):
            raise SystemExit("no agent (boot2)")
        a = srv.agent()
        rc, o = a.exec("cat /dev/evcore", timeout=40)
        print(o[-2500:], flush=True)
        ok = "VSOCK_TEST PASS" in o
    finally:
        try:
            p.kill()
        except Exception:
            pass
        try:
            backend.terminate()
        except Exception:
            pass
        try:
            srv.close()
        except Exception:
            pass
    print("HAIKU_VSOCK_TEST", "PASS" if ok else "FAIL")
    return ok


if __name__ == "__main__":
    sys.exit(0 if main() else 1)
