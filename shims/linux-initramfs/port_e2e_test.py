#!/usr/bin/env python3
"""Phase H end-to-end: evio-net port hotplug (PORT_ADD/REMOVE) on Linux initramfs."""
import json
import os
import pathlib
import shutil
import subprocess
import sys
import time
import urllib.request

API = "http://127.0.0.1:5995/api/command"


def main() -> int:
    work = pathlib.Path(os.environ.get("WORK", "/work/val-linux-port"))
    shutil.rmtree(work, ignore_errors=True)
    (work / "wd").mkdir(parents=True)
    kernel = os.environ.get("KERNEL", "/boot/vmlinuz")
    initrd = os.environ.get("INITRD", "/work/val-linux-shmem-initrd.cpio.gz")
    empty = work / "empty.raw"
    with open(empty, "wb") as f:
        f.truncate(16 << 20)
    cfg = work / "machine.toml"
    cfg.write_text(f'''machine = "q35"
memory_mib = 512
vcpus = 1
work_dir = "{work}/wd"
serial_log = "{work}/serial.log"
kernel = "{kernel}"
initrd = "{initrd}"
cmdline = "console=ttyS0 rdinit=/init panic=-1 port_e2e=1 initcall_blacklist=virtio_mmio_init,virtio_pci_init"
irqchip = "kernel"
[[disks]]
path = "{empty}"
overlay = false
[storage]
controller = "virtio-blk"
[display]
device = "none"
sercon = true
[acpi]
tables = true
[network]
device = "virtio-net"
mac = "52:54:00:56:4d:01"
[virtio]
# the evio driver negotiates EVIO_MANAGED so a non-zero reserved volume id stays
# authoritative after VOLUME_REMOVE (see easy-hypervisor virtio_pci_blk_proto.rs)
evio_offer = true
[virtio.evio-channel]
enabled = true
transport = "auto"
listen = "evrp:"
''')
    log = open(work / "serve.log", "wb")
    proc = subprocess.Popen(
        [os.environ.get("EHYP", "/work/repos/easy-hypervisor/target/release/ehyp"),
         "serve", "--standalone", "--config", str(cfg), "--listen", "127.0.0.1:5995"],
        stdout=log, stderr=subprocess.STDOUT, stdin=subprocess.DEVNULL, start_new_session=True)
    try:
        serial = work / "serial.log"
        deadline = time.time() + 45
        ready = False
        while time.time() < deadline:
            if serial.exists():
                t = serial.read_bytes()
                if b"SHIM: port_e2e READY" in t:
                    ready = True
                    break
                if b"SHIM: port_e2e" in t and b"fail" in t:
                    break
            time.sleep(0.25)
        text = serial.read_text(errors="replace") if serial.exists() else ""
        print("serial tail:\n" + "\n".join(text.splitlines()[-10:]), flush=True)
        if not ready:
            print("guest never became READY")
            return 1
        req = {"command": "evio_port", "op": "add", "id": 1, "mac": "52:54:00:12:34:56"}
        r = urllib.request.Request(API, data=json.dumps(req).encode(),
                                   headers={"Content-Type": "application/json"})
        with urllib.request.urlopen(r, timeout=20) as f:
            print("evio_port add ->", f.read().decode()[:300], flush=True)
        deadline = time.time() + 15
        while time.time() < deadline:
            text = serial.read_text(errors="replace") if serial.exists() else ""
            if "SHIM: PORT_E2E" in text:
                break
            time.sleep(0.25)
        req = {"command": "evio_port", "op": "remove", "id": 1}
        r = urllib.request.Request(API, data=json.dumps(req).encode(),
                                   headers={"Content-Type": "application/json"})
        with urllib.request.urlopen(r, timeout=20) as f:
            print("evio_port remove ->", f.read().decode()[:300], flush=True)
        deadline = time.time() + 10
        while time.time() < deadline:
            text = serial.read_text(errors="replace") if serial.exists() else ""
            if "SHIM: PORT_REMOVE_E2E" in text:
                break
            time.sleep(0.25)
        for line in text.splitlines():
            if "SHIM:" in line:
                print(line, flush=True)
        ok = "SHIM: PORT_E2E PASS" in text and "SHIM: PORT_REMOVE_E2E PASS" in text
        print("EVIO_PORT_E2E PASS" if ok else "EVIO_PORT_E2E FAIL")
        return 0 if ok else 1
    finally:
        if proc.poll() is None:
            proc.kill()
            proc.wait()
        log.close()


if __name__ == "__main__":
    sys.exit(main())
