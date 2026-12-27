#!/usr/bin/env python3
"""Linux FileOS end-to-end test for the native ALSA virtio-snd card in evcore.ko.

Boots the FileOS Linux scratch disk with a QEMU virtio-sound-pci device backed
by a WAV audiodev, loads evcore.ko (which registers the ALSA card `evcore-snd`
on 1af4:1059) and runs the static `snd_test` binary inside the guest.  The test
checks the ALSA card/PCM sysfs entries, the guest `SND_TEST PASS` line and that
the WAV sink received non-silent PCM frames.
"""
import os, pathlib, shutil, socket, struct, subprocess, sys, time

WORK = pathlib.Path(os.environ.get("WORK", "/tmp/evcore-lx-snd"))
DISK = os.environ.get("DISK", "/tmp/evcore-linux-scratch.raw")
KO = os.environ.get("KO", os.path.join(os.path.dirname(os.path.abspath(__file__)), "evcore.ko"))
SND_TEST = os.environ.get("SND_TEST", os.path.join(os.path.dirname(os.path.abspath(__file__)), "snd_test"))
CPU = os.environ.get("CPU", "Skylake-Client-v4")

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import evrp_test as T


def main():
    WORK.mkdir(parents=True, exist_ok=True)
    for p in (T.SOCK, T.CONSOLE):
        try:
            os.unlink(p)
        except FileNotFoundError:
            pass
    srv = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    srv.bind(T.SOCK)
    srv.listen(4)

    disk = WORK / "disk.raw"
    shutil.copy2(DISK, disk)
    ROOT_OFF = 133120 * 512
    ROOT_LEN = 141540864
    rootimg = WORK / "root.ext4"
    with open(disk, "rb") as f:
        f.seek(ROOT_OFF)
        rootimg.write_bytes(f.read(ROOT_LEN))
    for src, dst in ((KO, "/usr/local/bin/evcore.ko"), (SND_TEST, "/usr/local/bin/snd_test")):
        subprocess.run(["debugfs", "-w", "-R", "rm %s" % dst, str(rootimg)], capture_output=True)
        subprocess.run(["debugfs", "-w", "-R", "write %s %s" % (src, dst), str(rootimg)], capture_output=True)
    with open(disk, "r+b") as f:
        f.seek(ROOT_OFF)
        f.write(rootimg.read_bytes())

    varsfd = WORK / "vars.fd"
    srcvars = os.environ.get("EVCORE_OVMF_VARS", "/tmp/lx_vars.fd")
    shutil.copy2(srcvars if os.path.exists(srcvars) else "/usr/share/OVMF/OVMF_VARS_4M.fd", varsfd)
    wav = WORK / "snd.wav"
    cmd = [
        "qemu-system-x86_64", "-machine", "q35,accel=kvm,vmport=off", "-cpu", CPU,
        "-smp", "2", "-m", "1024", "-display", "none",
        "-drive", "if=pflash,format=raw,readonly=on,file=/usr/share/OVMF/OVMF_CODE_4M.fd",
        "-drive", "if=pflash,format=raw,file=%s" % varsfd,
        "-drive", "file=%s,if=none,format=raw,id=target" % disk,
        "-device", "ide-hd,drive=target,bus=ide.0",
        "-chardev", "socket,id=ser0,path=%s,server=off" % T.SOCK,
        "-device", "virtio-serial-pci-non-transitional",
        "-device", "virtserialport,chardev=ser0,name=fileos",
        "-audiodev", "wav,id=a0,path=%s" % wav,
        "-device", "virtio-sound-pci,audiodev=a0,disable-legacy=on",
        "-chardev", "file,id=dbg,path=%s" % T.CONSOLE,
        "-device", "isa-serial,chardev=dbg",
    ]
    p = subprocess.Popen(cmd, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    ok = False
    try:
        srv.settimeout(120)
        conn, _ = srv.accept()
        conn.settimeout(10)
        c = T.Conn(conn)
        dl = time.time() + 90
        while time.time() < dl:
            try:
                if c.call(T.PING, timeout=5) == b"":
                    break
            except Exception:
                time.sleep(1)
        time.sleep(2)

        def sh(cmdline, t=20):
            rp = c.call(T.EXEC, T.enc_exec(shell=cmdline, timeout=t))
            rc, pid = struct.unpack_from("<iQ", rp, 0)
            assert rc == 0, rc
            rp = c.call(T.JOB, struct.pack("<QB", pid, 1), timeout=t + 10)
            rc2, state, code, out, err = T.dec_job(rp)
            return state, code, out, err

        st, code, out, err = sh("cat /var/log/evcore.log; echo ---; cat /var/log/snd.log; "
                                "echo ---; cat /proc/asound/cards; cat /proc/asound/pcm; ls /dev/snd; "
                                "echo ---; dmesg | grep -iE 'evcore-aux.*snd'")
        print(out.decode(errors="replace"), flush=True)
        snd_ok = (b"virtio-snd registered as ALSA card" in out and b"SND_TEST PASS" in out and
                  b"evcore-snd" in out and b"pcmC1D0p" in out)
        if not snd_ok:
            print("snd_ok failed:", b"virtio-snd registered as ALSA card" in out, b"SND_TEST PASS" in out, b"evcore-snd" in out, b"pcmC1D0p" in out, flush=True)
        wav_ok = False
        if wav.exists() and wav.stat().st_size > 44:
            raw = wav.read_bytes()
            # QEMU keeps the WAV header's RIFF/data sizes at 0 while streaming;
            # parse the fmt chunk and scan the remaining payload directly.
            channels = sampwidth = rate = 0
            off = raw.find(b"data")
            if off >= 0 and raw[:4] == b"RIFF":
                fmt = raw.find(b"fmt ")
                if fmt >= 0:
                    _tag, channels, rate = struct.unpack_from("<HHI", raw, fmt + 8)
                    sampwidth = struct.unpack_from("<H", raw, fmt + 22)[0] // 8
                payload = raw[off + 8:]
                samples = struct.unpack("<" + "h" * (len(payload) // 2), payload) if sampwidth == 2 else ()
                nz = sum(1 for s in samples if s != 0)
                wav_ok = channels == 2 and sampwidth == 2 and nz > 100
                print("WAV: rate=%d bytes=%d nonzero=%d" % (rate, len(payload), nz), flush=True)
        ok = snd_ok and wav_ok
    finally:
        try:
            p.terminate()
            p.wait(5)
        except Exception:
            try:
                p.kill()
            except Exception:
                pass
        try:
            srv.close()
        except Exception:
            pass
    print("LINUX_SND_TEST", "PASS" if ok else "FAIL", flush=True)
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
