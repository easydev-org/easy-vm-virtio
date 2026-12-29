#!/usr/bin/env python3
"""QEMU microvm test for the Phase-1 virtio-serial core + Linux shim.

Runs the initramfs `init` in a QEMU microvm with a virtio-serial device whose named port is
connected to a host-side unix socket. Speaks the tiny line protocol:

    guest -> host: GUEST_READY
    host  -> guest: ping:<payload>
    guest -> host:  pong:<payload>
    host  -> guest: quit
"""
import os, pathlib, socket, subprocess, sys, time

ACCEL = os.environ.get("ACCEL", "kvm")
WORK = os.environ.get("WORK", "/tmp/virtio_test")

KERNEL = os.environ.get("KERNEL", os.path.join(WORK, "linux-microvm-bzImage"))
INITRD = os.environ.get("INITRD", os.path.join(WORK, "initrd.cpio.gz"))
SOCK = os.environ.get("SOCK", os.path.join(WORK, "serial.sock"))
CONSOLE = os.environ.get("CONSOLE", os.path.join(WORK, "console.log"))

def main():
    for p in (SOCK, CONSOLE):
        try: os.unlink(p)
        except FileNotFoundError: pass
    srv = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    srv.bind(SOCK); srv.listen(1)
    if os.environ.get("PCI", "0") == "1":
        cmd = [
            "qemu-system-x86_64",
            "-machine", "q35,accel=%s,vmport=off" % ACCEL,
            "-cpu", os.environ.get("CPU", "Skylake-Client-v4"), "-smp", "1", "-m", "512",
            "-display", "none", "-no-reboot",
            "-serial", "file:%s" % CONSOLE,
            "-kernel", KERNEL, "-initrd", INITRD,
            "-append", "console=ttyS0 rdinit=/init panic=-1 pci=1 initcall_blacklist=virtio_pci_driver",
            "-device", "virtio-serial-pci-non-transitional",
            "-chardev", "socket,id=ser0,path=%s,server=off" % SOCK,
            "-device", "virtserialport,chardev=ser0,name=fileos",
        ]
    else:
        cmd = [
            "qemu-system-x86_64",
            "-machine", "microvm,accel=%s,acpi=on,pic=on,rtc=on,pcie=off,graphics=off" % ACCEL,
            "-cpu", os.environ.get("CPU", "Skylake-Client-v4"), "-smp", "1", "-m", "512",
            "-display", "none", "-no-reboot",
            "-serial", "file:%s" % CONSOLE,
            "-kernel", KERNEL, "-initrd", INITRD,
            "-append", "console=ttyS0 rdinit=/init panic=-1 initcall_blacklist=virtio_mmio_init",
            "-global", "virtio-mmio.force-legacy=false",
            "-device", "virtio-serial-device",
            "-chardev", "socket,id=ser0,path=%s,server=off" % SOCK,
            "-device", "virtserialport,chardev=ser0,name=fileos",
        ]
    pathlib.Path(WORK).mkdir(parents=True, exist_ok=True)
    errlog = pathlib.Path(os.path.join(WORK, "qemu.stderr.log"))
    errf = open(errlog, "wb")
    proc = subprocess.Popen(cmd, stderr=errf, stdout=errf)
    srv.settimeout(20)
    conn = None
    ok = False
    try:
        conn, _ = srv.accept()
        conn.settimeout(10)
        buf = b""
        # Wait for GUEST_READY
        deadline = time.time() + 20
        while b"\n" not in buf and time.time() < deadline:
            try:
                d = conn.recv(4096)
            except socket.timeout:
                break
            if not d: break
            buf += d
        print("HOST got:", buf.decode(errors="replace").strip(), flush=True)
        if b"GUEST_READY" in buf:
          ok = True
          for i in range(1, 6):
            payload = "hello-%d-%s" % (i, "x" * (i * 100))
            conn.sendall(("ping:%s\n" % payload).encode())
            line = b""
            deadline = time.time() + 10
            while b"\n" not in line and time.time() < deadline:
                try:
                    d = conn.recv(4096)
                except socket.timeout:
                    break
                if not d: break
                line += d
            got = line.decode(errors="replace").strip()
            want = "pong:" + payload
            print("HOST ping %d -> %r" % (i, got[:60]), flush=True)
            if got != want:
                print("FAIL: expected %r" % want[:60], flush=True); ok = False; break
          conn.sendall(b"quit\n")
          try:
            conn.recv(4096)
          except Exception:
            pass
        else:
          print("FAIL: no GUEST_READY", flush=True)
    finally:
        if conn: conn.close()
        srv.close()
        try:
            proc.wait(timeout=15)
        except subprocess.TimeoutExpired:
            proc.kill()
        errf.close()
    rc = proc.returncode
    print("qemu exit=%s" % rc, flush=True)
    try:
        err = errlog.read_text(errors="replace").strip()
        if err:
            print("qemu stderr:", err[-2000:], flush=True)
    except Exception:
        pass
    console = pathlib.Path(CONSOLE).read_text(errors="replace") if pathlib.Path(CONSOLE).exists() else ""
    print("--- console (shim lines) ---")
    lines = console.splitlines()
    shown = [l for l in lines if "SHIM" in l or "virtio-core" in l or "virtio" in l.lower()]
    for l in (shown if ok else lines[-40:]):
        print(l[:200])
    print("--- end (console lines=%d) ---" % len(lines))
    return 0 if ok else 1

if __name__ == "__main__":
    sys.exit(main())
