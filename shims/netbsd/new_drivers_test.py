import os, pathlib, shutil, sys
sys.path.insert(0, os.environ.get("FILEOS_PY", "/root/ef6"))
from fileos.launch import Appliance

DISK = "/tmp/cache/disk-netbsd.raw"
KMOD = "/tmp/evcore.kmod"
WORK = pathlib.Path("/tmp/nb_new_w")
shutil.rmtree(WORK, ignore_errors=True)
WORK.mkdir(parents=True)
share = WORK / "share"
share.mkdir()
(share / "hello.txt").write_text("hello from 9p host\n")
blk = WORK / "scsi.raw"
with open(blk, "wb") as f:
    f.truncate(4 * 1024 * 1024)
extra = [
    "-device", "virtio-keyboard-pci,disable-legacy=on",
    "-fsdev", "local,path=%s,security_model=none,id=p9dev" % share,
    "-device", "virtio-9p-pci-non-transitional,fsdev=p9dev,mount_tag=evtest",
    "-device", "virtio-scsi-pci-non-transitional,id=scsi0",
    "-drive", "file=%s,if=none,format=raw,id=sd0" % blk,
    "-device", "scsi-hd,drive=sd0,bus=scsi0.0",
    "-device", "virtio-gpu-pci,disable-legacy=on",
    "-audiodev", "none,id=a0",
    "-device", "virtio-sound-pci,audiodev=a0,disable-legacy=on",
]
a = Appliance(WORK / "vm", kernel=None, appliance_disk=DISK, target=None,
              machine="q35,accel=kvm,vmport=off", boot_mode="firmware", hotplug_usb=True,
              usb_ctrl="qemu-xhci", mem_mib=2048, smp=1, accel="kvm", cpu="Skylake-Client-v4",
              ovmf_code="/usr/share/OVMF/OVMF_CODE_4M.fd", ovmf_vars="/usr/share/OVMF/OVMF_VARS_4M.fd",
              extra=extra)
ok = False
try:
    a.start(agent_timeout=180)
    a.agent().write("/tmp/evcore.kmod", pathlib.Path(KMOD).read_bytes())
    cmd = "chmod 644 /tmp/evcore.kmod; modload /tmp/evcore.kmod 2>&1; echo MOD_RC=$?; sleep 2; dmesg > /tmp/dm.txt; tail -60 /tmp/dm.txt"
    rc, out = a.agent().exec(cmd, timeout=90)
    print(out, flush=True)
    ok = all(("%s_TEST PASS" % n) in out for n in ["INPUT", "P9", "SCSI", "GPU", "SND"])
finally:
    try:
        a.stop()
    except Exception:
        pass
print("NETBSD_NEW_TEST", "PASS" if ok else "FAIL")
