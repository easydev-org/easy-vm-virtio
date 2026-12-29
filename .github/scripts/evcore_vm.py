#!/usr/bin/env python3
"""Build an evcore shim inside an anyvm.org builder VM (DragonFly / illumos).

Usage:
  evcore_vm.py dragonfly --shim shims/dragonfly --core shims/dragonfly/virtio_core_kmod.o --out dist/evcore-dragonfly-amd64.ko
  evcore_vm.py illumos   --shim shims/illumos   --core shims/illumos/virtio_core_kmod.o   --out dist/evcore-illumos-amd64

The builder images (anyvm-org/dragonflybsd-builder, anyvm-org/omnios-builder), their SSH host
keys and the DragonFly toolchain tarballs are the same ones easy-vm-filemod's kernel CI uses.
"""
import argparse
import os
import pathlib
import subprocess
import sys
import time

DFLY_VERSION = "6.4.2"
DFLY_REPO = "anyvm-org/dragonflybsd-builder"
DFLY_TAG = "v2.0.8"
OMNIOS_RELEASE = "r151060-build"
OMNIOS_REPO = "anyvm-org/omnios-builder"
OMNIOS_TAG = "v2.1.4"


def say(msg):
    print("evcore-vm: %s" % msg, flush=True)


def fetch(url, dest):
    dest = pathlib.Path(dest)
    if dest.exists() and dest.stat().st_size > 0:
        return dest
    dest.parent.mkdir(parents=True, exist_ok=True)
    r = subprocess.run(["curl", "-fsSL", "--retry", "5", "--retry-all-errors", "--retry-delay", "3",
                        "-C", "-", "-o", str(dest), url])
    if r.returncode != 0:
        raise SystemExit("fetch failed: %s" % url)
    return dest


def scp(port, key, src, remote):
    r = subprocess.run(["scp", "-o", "StrictHostKeyChecking=no", "-o", "UserKnownHostsFile=/dev/null",
                        "-o", "LogLevel=ERROR", "-P", str(port), "-i", str(key),
                        str(src), "root@127.0.0.1:" + remote], capture_output=True, text=True)
    if r.returncode != 0:
        raise SystemExit("scp %s failed: %s" % (src, (r.stderr or "")[-300:]))


class VM:
    def __init__(self, work, qcow2, key, *, mem=4096, smp=4, port=11030, disk_if="virtio",
                 nic="virtio-net-pci", cpu="host,kvm=on,l3-cache=on,+hypervisor,migratable=no,+invtsc,pmu=off",
                 machine="pc,accel=kvm,hpet=off,smm=off,graphics=on,vmport=off,usb=on"):
        self.work = pathlib.Path(work); self.work.mkdir(parents=True, exist_ok=True)
        self.qcow2 = pathlib.Path(qcow2); self.key = pathlib.Path(key)
        self.mem = mem; self.smp = smp; self.port = port
        self.disk_if = disk_if; self.nic = nic; self.cpu = cpu; self.machine = machine
        self.proc = None

    def ssh_base(self):
        return ["ssh", "-o", "StrictHostKeyChecking=no", "-o", "UserKnownHostsFile=/dev/null",
                "-o", "ConnectTimeout=10", "-o", "LogLevel=ERROR", "-p", str(self.port),
                "-i", str(self.key), "root@127.0.0.1"]

    def start(self):
        console = self.work / "console.log"
        cmd = ["qemu-system-x86_64", "-machine", self.machine, "-cpu", self.cpu,
               "-smp", str(self.smp), "-m", str(self.mem),
               "-serial", "file:%s" % console, "-display", "none",
               "-rtc", "base=utc,clock=host,driftfix=slew",
               "-drive", "file=%s,if=%s,format=qcow2,snapshot=on,discard=unmap,detect-zeroes=unmap"
                         % (self.qcow2, "none" if self.disk_if == "ahci" else self.disk_if),
               "-netdev", "user,id=net0,net=192.168.122.0/24,dhcpstart=192.168.122.10,ipv6=off,"
                          "hostfwd=tcp:127.0.0.1:%d-:22" % self.port,
               "-device", self.nic + ",netdev=net0"]
        self.proc = subprocess.Popen(cmd, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        deadline = time.time() + 600
        while time.time() < deadline:
            if self.proc.poll() is not None:
                raise SystemExit("qemu exited (%s)" % self.proc.returncode)
            r = subprocess.run(self.ssh_base() + ["true"], capture_output=True, timeout=20)
            if r.returncode == 0:
                say("guest booted")
                return self
            time.sleep(3)
        raise SystemExit("guest ssh never came up")

    def run(self, cmd, timeout=900):
        # Feed the script on stdin to a POSIX `sh -s`: the builder images' login shell is csh/tcsh
        # (DragonFly) which rejects `2>&1` / heredocs as "Ambiguous output redirect".
        r = subprocess.run(self.ssh_base() + ["sh -s"], input=cmd, capture_output=True,
                           text=True, timeout=timeout)
        return r.returncode, (r.stdout or "") + (r.stderr or "")

    def read(self, remote, local):
        r = subprocess.run(["scp", "-o", "StrictHostKeyChecking=no", "-o", "UserKnownHostsFile=/dev/null",
                            "-o", "LogLevel=ERROR", "-P", str(self.port), "-i", str(self.key),
                            "root@127.0.0.1:" + remote, str(local)], capture_output=True, text=True)
        if r.returncode != 0:
            raise SystemExit("scp out failed: %s" % (r.stderr or "")[-300:])

    def stop(self):
        if self.proc is not None and self.proc.poll() is None:
            self.proc.kill(); self.proc.wait()


def build_dragonfly(shim, core, out):
    work = pathlib.Path("work/dragonfly")
    base = "https://github.com/%s/releases/download/%s" % (DFLY_REPO, DFLY_TAG)
    key = fetch("%s/dragonflybsd-%s-host.id_rsa" % (base, DFLY_VERSION), work / "host.id_rsa")
    os.chmod(key, 0o600)
    qcow2 = work / ("dragonflybsd-%s.qcow2" % DFLY_VERSION)
    if not qcow2.exists():
        zst = fetch("%s/dragonflybsd-%s.qcow2.zst" % (base, DFLY_VERSION), work / "dfly.qcow2.zst")
        subprocess.run(["zstd", "-d", "-q", "-f", str(zst), "-o", str(qcow2)], check=True)
    src = fetch("https://github.com/DragonFlyBSD/DragonFlyBSD/archive/refs/tags/v%s.tar.gz" % DFLY_VERSION,
                work / "dfly-src.tar.gz")
    tc1 = fetch("https://github.com/easydev-org/easy-vm-filemod/releases/download/kernel-deps-v1/dftoolchain.tar.gz",
                work / "dftoolchain.tar.gz")
    tc2 = fetch("https://github.com/easydev-org/easy-vm-filemod/releases/download/kernel-deps-v1/dftc2.tar.gz",
                work / "dftc2.tar.gz")
    conf = fetch("https://raw.githubusercontent.com/easydev-org/easy-vm-filemod/main/fileos/builder/dragonfly-appliance.conf",
                 work / "dragonfly-appliance.conf")
    vm = VM(work / "vm", qcow2, key, mem=4096, smp=8, port=11030, disk_if="ide",
            cpu="Broadwell-v4,+hypervisor,+invtsc,pmu=off")
    try:
        vm.start()
        scp(vm.port, key, src, "/tmp/dfly-src.tar.gz")
        scp(vm.port, key, tc1, "/tmp/dftoolchain.tar.gz")
        scp(vm.port, key, tc2, "/tmp/dftc2.tar.gz")
        scp(vm.port, key, conf, "/tmp/EASYFSMOD64.conf")
        scp(vm.port, key, shim / "evcore.c", "/tmp/evcore.c")
        scp(vm.port, key, shim.parent / "common" / "evcore_abi.h", "/tmp/evcore_abi.h")
        scp(vm.port, key, core, "/tmp/virtio_core_kmod.o")
        scp(vm.port, key, shim / "Makefile", "/tmp/evcore-Makefile")
        rc, o = vm.run("rm -rf /usr/src && mkdir -p /usr/src && tar xzf /tmp/dfly-src.tar.gz -C /usr/src --strip-components=1 && "
                       "cd / && tar xzf /tmp/dftoolchain.tar.gz 2>&1 | tail -1; tar xzf /tmp/dftc2.tar.gz 2>&1 | tail -1; "
                       "chmod -R u+rwX,go+rX /usr/libexec/gcc47 /usr/libexec/gcc80 /usr/libexec/binutils227 /usr/libexec/binutils234 "
                       "/usr/lib/gcc47 /usr/lib/gcc80 2>&1; "
                       "chmod +x /usr/libexec/gcc80/* /usr/libexec/gcc47/* /usr/libexec/binutils234/elf/* /usr/libexec/binutils227/elf/* 2>/dev/null; "
                       "cp -f /usr/libexec/binutils234/elf/as /usr/bin/as; cp -f /usr/libexec/binutils234/elf/ld.bfd /usr/bin/ld; "
                       "cp -f /usr/libexec/binutils227/elf/nm /usr/bin/nm; chmod +x /usr/bin/as /usr/bin/ld /usr/bin/nm /usr/bin/cc /usr/bin/gcc /usr/bin/c++ /usr/bin/g++ /usr/bin/cpp 2>/dev/null; "
                       "cd /usr/src && for f in sys/conf/kern.pre.mk sys/conf/kmod.mk share/mk/sys.mk; do sed -i '' 's/-pipe //g; s/ -pipe//g' $f; done; "
                       "sed 's|shared -nostdlib hack.c|shared -nostdlib -fno-use-linker-plugin hack.c|' sys/conf/kern.post.mk > /tmp/kp && mv /tmp/kp sys/conf/kern.post.mk; "
                       "sed 's|SYSTEM_LD= @${CC} -nostdlib|SYSTEM_LD= @${CC} -fno-use-linker-plugin -nostdlib|' sys/conf/kern.pre.mk > /tmp/kr && mv /tmp/kr sys/conf/kern.pre.mk; "
                       "cp /tmp/EASYFSMOD64.conf /usr/src/sys/config/EASYFSMOD64 && "
                       "rm -rf /usr/obj/usr/src/sys/EASYFSMOD64 && mkdir -p /usr/obj/usr/src/sys/EASYFSMOD64 && "
                       "cd /usr/src/sys/config && config -d /usr/obj/usr/src/sys/EASYFSMOD64 EASYFSMOD64 2>&1 | tail -2 && "
                       "cd /usr/obj/usr/src/sys/EASYFSMOD64 && make -j1 WERROR= KERNEL=kernel depend >/dev/null 2>&1 && "
                       "make -j1 WERROR= genassym.o assym.s >/dev/null 2>&1 && "
                       "make -j4 WERROR= KERNEL=kernel 2>&1 | tail -5", timeout=3600)
        say("kernel build rc=%d %s" % (rc, (o or "").strip()[-200:]))
        # DragonFly's base binutils ld (2.17-era) segfaults linking evcore.o + the Rust core
        # ("collect2: fatal error: ld terminated with signal 11"). Link with the toolchain's
        # binutils 2.34 ld.bfd (installed as /usr/bin/ld earlier, but bsd.kmod.mk uses LD?=ld
        # which may pick /usr/bin/ld; force LD to the 2.34 binary explicitly).
        # DragonFly's base binutils ld (2.17-era) segfaults linking evcore.o + the Rust core
        # ("collect2: fatal error: ld terminated with signal 11"). The toolchain unpack put
        # binutils 2.34's ld.bfd in /usr/libexec/binutils234/elf/; gcc invokes `collect2` which
        # searches PATH for `ld`, so run make with a PATH whose ld/as are the 2.34 binaries.
        rc, o = vm.run("mkdir -p /tmp/evbuild /tmp/evbin && cp /tmp/evcore.c /tmp/evcore_abi.h /tmp/virtio_core_kmod.o /tmp/evcore-Makefile /tmp/evbuild/ && "
                       "ln -sf /usr/libexec/binutils234/elf/ld.bfd /tmp/evbin/ld && "
                       "ln -sf /usr/libexec/binutils234/elf/as /tmp/evbin/as && "
                       "cd /tmp/evbuild && mv evcore-Makefile Makefile && "
                       "export PATH=/tmp/evbin:$PATH; which ld as; ld --version 2>&1 | head -1; "
                       "make KERNBUILDDIR=/usr/obj/usr/src/sys/EASYFSMOD64 WERROR= 2>&1 | tail -8", timeout=1800)
        say("evcore build rc=%d %s" % (rc, (o or "").strip()[-300:]))
        rc, o = vm.run("test -s /tmp/evbuild/evcore.ko && echo KO_YES || echo KO_NO")
        if "KO_YES" not in (o or ""):
            raise SystemExit("dragonfly evcore.ko build failed")
        pathlib.Path(out).parent.mkdir(parents=True, exist_ok=True)
        vm.read("/tmp/evbuild/evcore.ko", out)
        say("built %s (%d bytes)" % (out, pathlib.Path(out).stat().st_size))
    finally:
        vm.stop()


def build_illumos(shim, core, out):
    work = pathlib.Path("work/illumos")
    base = "https://github.com/%s/releases/download/%s" % (OMNIOS_REPO, OMNIOS_TAG)
    key = fetch("%s/omnios-%s-host.id_rsa" % (base, OMNIOS_RELEASE), work / "host.id_rsa")
    os.chmod(key, 0o600)
    qcow2 = work / ("omnios-%s.qcow2" % OMNIOS_RELEASE)
    if not qcow2.exists():
        zst = fetch("%s/omnios-%s.qcow2.zst" % (base, OMNIOS_RELEASE), work / "omnios.qcow2.zst")
        subprocess.run(["zstd", "-d", "-q", "-f", str(zst), "-o", str(qcow2)], check=True)
    vm = VM(work / "vm", qcow2, key, mem=6144, smp=8, port=11031, disk_if="virtio", nic="e1000",
            cpu="Broadwell-v4,+hypervisor,+invtsc,pmu=off")
    try:
        vm.start()
        vm.run("echo 'nameserver 192.168.122.3' > /etc/resolv.conf", timeout=60)
        scp(vm.port, key, shim / "evcore.c", "/tmp/evcore.c")
        scp(vm.port, key, shim / "evio_net.c", "/tmp/evio_net.c")
        scp(vm.port, key, shim.parent / "common" / "evcore_abi.h", "/tmp/evcore_abi.h")
        scp(vm.port, key, core, "/tmp/virtio_core_kmod.o")
        scp(vm.port, key, shim / "Makefile", "/tmp/Makefile")
        inc_tgz = work / "illumos-include.tgz"
        subprocess.run(["tar", "-czf", str(inc_tgz), "-C", str(shim), "include"], check=True)
        scp(vm.port, key, inc_tgz, "/tmp/illumos-include.tgz")
        rc, o = vm.run("rm -rf /tmp/ilbuild && mkdir -p /tmp/ilbuild && "
                       "cp /tmp/evcore.c /tmp/evio_net.c /tmp/evcore_abi.h /tmp/virtio_core_kmod.o /tmp/Makefile /tmp/ilbuild/ && "
                       "tar xzf /tmp/illumos-include.tgz -C /tmp/ilbuild && "
                       "cd /tmp/ilbuild && "
                       # illumos /usr/bin/make is Sun make (not GNU make) and rejects the GNU
                       # CFLAGS line continuation in the shim Makefile; use gmake.
                       "GMAKE=$(command -v gmake || echo /usr/bin/gmake); "
                       "$GMAKE -f /tmp/ilbuild/Makefile CC=/opt/gcc-14/bin/gcc LD=/usr/bin/ld evcore 2>&1 | tail -8", timeout=1800)
        say("evcore build rc=%d %s" % (rc, (o or "").strip()[-300:]))
        rc, o = vm.run("test -s /tmp/ilbuild/evcore && echo KO_YES || echo KO_NO")
        if "KO_YES" not in (o or ""):
            raise SystemExit("illumos evcore build failed")
        pathlib.Path(out).parent.mkdir(parents=True, exist_ok=True)
        vm.read("/tmp/ilbuild/evcore", out)
        say("built %s (%d bytes)" % (out, pathlib.Path(out).stat().st_size))
    finally:
        vm.stop()


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("os", choices=["dragonfly", "illumos"])
    ap.add_argument("--shim", required=True)
    ap.add_argument("--core", required=True)
    ap.add_argument("--out", required=True)
    a = ap.parse_args()
    shim = pathlib.Path(a.shim).resolve(); core = pathlib.Path(a.core).resolve(); out = a.out
    if a.os == "dragonfly":
        build_dragonfly(shim, core, out)
    else:
        build_illumos(shim, core, out)
    return 0


if __name__ == "__main__":
    sys.exit(main())
