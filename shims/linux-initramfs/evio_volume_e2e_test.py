#!/usr/bin/env python3
"""Phase G end-to-end: evio-blk multi-volume hotplug (VOLUME_ADD) on Linux.

Boots q35 with a PCI virtio-blk (1af4:1042) as the controller and an evio-channel (1af4:106a,
listen=evrp:). The initramfs shim drives virtio-blk instance 0 (volume 0) and connects the
evio-channel control plane (channel 0 HELLO/CAPS, VOLUME_ADD/REMOVE callback). The host then:
  1. waits for "SHIM: vol_e2e READY" (control plane negotiated),
  2. calls ehyp HTTP `{"command":"evio_volume","op":"add","path":".../extra.raw","id":1}` which
     attaches the backing disk to the virtio-blk controller and sends VOLUME_ADD on channel 0,
  3. the guest callback creates the volume and reads its first bytes through the request header
     `reserved` volume id -> prints "SHIM: VOL_E2E PASS".
"""
import json
import os
import pathlib
import shutil
import subprocess
import sys
import time
import urllib.request

API = "http://127.0.0.1:5995/api/command"


def cmd(text, body=None, t=30):
    req = {"command": "agent", "text": text, "timeout_sec": t}
    if body is not None:
        req["body"] = body
    r = urllib.request.Request(API, data=json.dumps(req).encode(),
                               headers={"Content-Type": "application/json"})
    with urllib.request.urlopen(r, timeout=t + 20) as f:
        return json.loads(f.read().decode())


def main() -> int:
    work = pathlib.Path(os.environ.get("WORK", "/work/val-linux-vol"))
    shutil.rmtree(work, ignore_errors=True)
    (work / "wd").mkdir(parents=True)
    def_disk = work / "default.raw"
    with open(def_disk, "wb") as f:
        f.truncate(16 << 20)
    extra = work / "extra.raw"
    with open(extra, "wb") as f:
        f.write(b"EVIO-VOLUME-EXTRA-PAYLOAD" + b"\0" * 32)
        f.truncate(32 << 20)
    kernel = os.environ.get("KERNEL", "/boot/vmlinuz")
    initrd = os.environ.get("INITRD", "/work/val-linux-shmem-initrd.cpio.gz")
    cfg = work / "machine.toml"
    cfg.write_text(f'''machine = "q35"
memory_mib = 512
vcpus = 1
work_dir = "{work}/wd"
serial_log = "{work}/serial.log"
kernel = "{kernel}"
initrd = "{initrd}"
cmdline = "console=ttyS0 rdinit=/init panic=-1 vol_e2e=1 initcall_blacklist=virtio_mmio_init,virtio_pci_init"
irqchip = "kernel"
[[disks]]
path = "{def_disk}"
overlay = false
[storage]
controller = "virtio-blk"
[display]
device = "none"
sercon = true
[acpi]
tables = true
[virtio]
# the evio driver negotiates EVIO_MANAGED so a non-zero reserved volume id stays
# authoritative after VOLUME_REMOVE (see easy-hypervisor virtio_pci_blk_proto.rs)
evio_offer = true
[virtio.evio-channel]
enabled = true
transport = "auto"
listen = "evrp:"
[virtio.evio-shmem]
enabled = true
transport = "auto"
size_mib = 16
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
                if b"SHIM: vol_e2e READY" in t:
                    ready = True
                    break
                if b"SHIM: vol_e2e" in t and b"fail" in t:
                    break
            time.sleep(0.25)
        text = serial.read_text(errors="replace") if serial.exists() else ""
        print("serial tail:\n" + "\n".join(text.splitlines()[-10:]), flush=True)
        if not ready:
            print("guest never became READY")
            return 1
        # add volume 1 via host control command
        req = {"command": "evio_volume", "op": "add", "path": str(extra), "id": 1}
        r = urllib.request.Request(API, data=json.dumps(req).encode(),
                                   headers={"Content-Type": "application/json"})
        with urllib.request.urlopen(r, timeout=20) as f:
            print("evio_volume add ->", f.read().decode()[:300], flush=True)
        deadline = time.time() + 15
        while time.time() < deadline:
            text = serial.read_text(errors="replace") if serial.exists() else ""
            if "SHIM: VOL_E2E" in text:
                break
            time.sleep(0.25)
        # now remove volume 1 via the control plane
        req = {"command": "evio_volume", "op": "remove", "id": 1}
        r = urllib.request.Request(API, data=json.dumps(req).encode(),
                                   headers={"Content-Type": "application/json"})
        with urllib.request.urlopen(r, timeout=20) as f:
            print("evio_volume remove ->", f.read().decode()[:300], flush=True)
        deadline = time.time() + 10
        while time.time() < deadline:
            text = serial.read_text(errors="replace") if serial.exists() else ""
            if "SHIM: VOL_REMOVE_E2E" in text:
                break
            time.sleep(0.25)
        for line in text.splitlines():
            if "SHIM:" in line:
                print(line, flush=True)
        ok = "SHIM: VOL_E2E PASS" in text and "SHIM: VOL_REMOVE_E2E PASS" in text
        print("EVIO_VOL_E2E PASS" if ok else "EVIO_VOL_E2E FAIL")
        return 0 if ok else 1
    finally:
        if proc.poll() is None:
            proc.kill()
            proc.wait()
        log.close()


if __name__ == "__main__":
    sys.exit(main())
