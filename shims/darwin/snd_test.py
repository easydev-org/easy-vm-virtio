#!/usr/bin/env python3
"""PureDarwin end-to-end test for the native IOAudioFamily virtio-snd driver.

Boots a PureDarwin disk whose boot kernel collection contains evcore.bundle
built from this repo (EvAudioDevice/EvAudioEngine on 1af4:1059), attaches a
QEMU virtio-sound-pci device backed by a WAV audiodev and drives playback
through CoreAudio (`/bin/pcmplay`) over the serial console.  It verifies the
kernel report line, the coreaudiod client lifecycle log and that the WAV sink
captured non-silent PCM samples.

Env:
  EVCORE_PD_DISK  PureDarwin raw disk with evcore in the boot KC (required)
  EVCORE_SND_WORK scratch dir (default /tmp/pd_snd_w)
"""
import os, pathlib, shutil, socket, struct, subprocess, sys, time


def main():
    disk = os.environ.get("EVCORE_PD_DISK")
    if not disk:
        print("set EVCORE_PD_DISK to the PureDarwin test disk", file=sys.stderr)
        return 2
    work = pathlib.Path(os.environ.get("EVCORE_SND_WORK", "/tmp/pd_snd_w"))
    shutil.rmtree(work, ignore_errors=True)
    work.mkdir(parents=True)
    shutil.copy2(disk, work / "disk.raw")
    shutil.copy2("/usr/share/OVMF/OVMF_VARS_4M.fd", work / "vars.fd")
    ser = work / "serial.sock"
    qmp = str(work / "q.qmp")
    blk = work / "blk.raw"
    blk.write_bytes(b"\0" * (4 * 1024 * 1024))
    wav = work / "snd.wav"
    ls = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    ls.bind(str(work / "vser.sock"))
    ls.listen(1)
    cmd = ["qemu-system-x86_64", "-machine", "q35,accel=kvm,vmport=off", "-cpu", "Skylake-Client-v4",
           "-smp", "2", "-m", "2048", "-display", "none",
           "-chardev", "socket,id=ser0,path=%s,server=on,wait=off" % ser,
           "-serial", "chardev:ser0", "-qmp", "unix:%s,server=on,wait=off" % qmp,
           "-drive", "if=pflash,format=raw,readonly=on,file=/usr/share/OVMF/OVMF_CODE_4M.fd",
           "-drive", "if=pflash,format=raw,file=%s" % (work / "vars.fd"),
           "-drive", "file=%s,if=none,format=raw,id=hd0" % (work / "disk.raw"),
           "-device", "ide-hd,drive=hd0,bus=ide.0,bootindex=0",
           "-drive", "file=%s,if=none,format=raw,id=vb" % blk,
           "-device", "virtio-blk-pci-non-transitional,drive=vb",
           "-device", "virtio-rng-pci-non-transitional",
           "-device", "virtio-balloon-pci-non-transitional",
           "-device", "virtio-keyboard-pci,disable-legacy=on",
           "-audiodev", "wav,id=a0,path=%s" % wav,
           "-device", "virtio-sound-pci,audiodev=a0,disable-legacy=on",
           "-chardev", "socket,id=evs,path=%s,server=off" % (work / "vser.sock"),
           "-device", "virtio-serial-pci-non-transitional",
           "-device", "virtserialport,chardev=evs,name=fileos"]
    p = subprocess.Popen(cmd, stdout=subprocess.DEVNULL, stderr=open(str(work / "qemu.err"), "wb"))
    buf = bytearray()
    ok = False
    try:
        s = None
        for _ in range(100):
            try:
                s = socket.socket(socket.AF_UNIX)
                s.connect(str(ser))
                break
            except Exception:
                time.sleep(0.2)
        s.settimeout(1)
        q = None
        for _ in range(100):
            try:
                q = socket.socket(socket.AF_UNIX)
                q.connect(qmp)
                break
            except Exception:
                time.sleep(0.1)
        qf = q.makefile("rwb")
        qf.readline()
        qf.write(b'{"execute":"qmp_capabilities"}\n')
        qf.flush()
        qf.readline()

        def drain(t=1.0):
            end = time.time() + t
            while time.time() < end:
                try:
                    d = s.recv(65536)
                    if not d:
                        break
                    buf.extend(d)
                except socket.timeout:
                    pass

        t0 = time.time()
        while time.time() - t0 < 120:
            drain(1)
            t = buf.decode("utf-8", "replace")
            if "EVCORE_REPORT_END" in t and "rooting via boot-uuid" in t:
                break
        report = buf.decode("utf-8", "replace")
        print("REPORT:", [l for l in report.splitlines() if "virtio-snd" in l or "snd id=" in l][:4], flush=True)
        for _ in range(60):
            drain(1)
            if "[#" in buf.decode("utf-8", "replace") or "# " in buf.decode("utf-8", "replace")[-400:]:
                break
        s.sendall(b"dd if=/dev/urandom of=/tmp/pcm.raw bs=4096 count=2 2>/dev/null; "
                  b"/bin/pcmplay /tmp/pcm.raw; echo PCM_DONE=$?; "
                  b"cat /private/var/log/coreaudiod.log; echo LOG_DONE\r")
        drain(25)
        t = buf.decode("utf-8", "replace")
        idx = t.find("PCM_DONE")
        tail = t[idx:] if idx >= 0 else t[-4000:]
        print(tail[-2500:], flush=True)
        report_ok = ("virtio-snd registered as IOAudioDevice" in t and
                     "PCM_DONE=0" in t and
                     "Easy Hypervisor virtio-snd started" in t and
                     "client 0 left, it wrote" in t)
        wav_ok = False
        if wav.exists() and wav.stat().st_size > 44:
            raw = wav.read_bytes()
            off = raw.find(b"data")
            fmt = raw.find(b"fmt ")
            if fmt >= 0 and off >= 0:
                _tag, ch, rate = struct.unpack_from("<HHI", raw, fmt + 8)
                bits = struct.unpack_from("<H", raw, fmt + 22)[0]
                pay = raw[off + 8:]
                vals = struct.unpack("<" + "h" * (len(pay) // 2), pay) if bits == 16 else ()
                nz = sum(1 for x in vals if x != 0)
                print("WAV: ch=%d rate=%d bits=%d bytes=%d nonzero=%d" % (ch, rate, bits, len(pay), nz), flush=True)
                wav_ok = ch == 2 and bits == 16 and nz > 100
        ok = report_ok and wav_ok
    finally:
        open(str(work / "serial_final.log"), "wb").write(bytes(buf))
        try:
            p.terminate()
            p.wait(5)
        except Exception:
            try:
                p.kill()
            except Exception:
                pass
        for c in (ls,):
            try:
                c.close()
            except Exception:
                pass
    print("DARWIN_SND_TEST", "PASS" if ok else "FAIL", flush=True)
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
