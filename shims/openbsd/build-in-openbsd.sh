#!/bin/sh
# Build the OpenBSD EASYFSMOD_MP kernel with the evcore shim linked in.
# Usage: sh build-in-openbsd.sh [ /path/to/virtio_core_kmod.o ] [ /path/to/evcore.c ]
set -eu
CORE="${1:-/tmp/virtio_core_kmod.o}"
EVSRC="${2:-/tmp/evcore.c}"
ABI="${3:-/tmp/evcore_abi.h}"
cp "$EVSRC" /usr/src/sys/dev/pci/evcore.c
cp "$ABI" /usr/src/sys/dev/pci/evcore_abi.h
grep -q '^device evcore' /usr/src/sys/conf/files || echo 'device evcore {}' >> /usr/src/sys/conf/files
grep -q 'attach.*evcore at pci' /usr/src/sys/dev/pci/files.pci || \
    printf '\nattach\tevcore at pci\nfile\tdev/pci/evcore.c\t\tevcore\n' >> /usr/src/sys/dev/pci/files.pci
awk 'BEGIN{n=split("inteldrm intagp radeondrm amdgpu iwm iwx athn rtw rtwn bwfm ath uvideo utvfu virtio vioblk vio viomb viornd vioscsi vmmci viocon viogpu",a," ");for(i=1;i<=n;i++)b[a[i]]=1} {line=$0; if (line ~ /^[ \t]*#/ || NF<3) {print line; next} if ($2=="at") {dd=$1; pp=$3; sub(/[0-9?*]+$/,"",dd); sub(/[0-9?*]+$/,"",pp); if (dd in b || pp in b) {print "#" line; next}} print line} END{print ""; print "option MULTIPROCESSOR"; print "cpu* at mainbus?"; print "evcore* at pci?"}' /usr/src/sys/arch/amd64/conf/GENERIC > /usr/src/sys/arch/amd64/conf/EASYFSMOD_MP
# Register evblk in bdevsw (last slot) so /dev/evblk0 (block) works.
CONFC=/usr/src/sys/arch/amd64/amd64/conf.c
if ! grep -q evblk_open "$CONFC"; then
    python3 - "$CONFC" <<'PYEOF'
import sys
p=sys.argv[1]
s=open(p).read()
decl='''
/* evcore real virtio-blk block device */
extern int evblk_open(dev_t, int, int, struct proc *);
extern int evblk_close(dev_t, int, int, struct proc *);
extern void evblk_strategy(struct buf *);
extern int evblk_ioctl(dev_t, u_long, caddr_t, int, struct proc *);
extern int evblk_dump(dev_t, daddr_t, caddr_t, size_t);
extern daddr_t evblk_size(dev_t);
'''
s=s.replace('struct bdevsw\tbdevsw[] =', decl+'\nstruct bdevsw\tbdevsw[] =',1)
old='''\tbdev_notdef(),\t\t\t/* 19 was: RAIDframe disk driver */\n};'''
new='''\tbdev_notdef(),\t\t\t/* 19 was: RAIDframe disk driver */\n\t{ evblk_open, evblk_close, evblk_strategy, evblk_ioctl, evblk_dump, evblk_size, D_DISK },\n};'''
if old not in s:
    raise SystemExit("conf.c pattern not found")
s=s.replace(old,new,1)
open(p,'w').write(s)
PYEOF
fi
cd /usr/src/sys/arch/amd64/conf && config EASYFSMOD_MP
O=/usr/obj/sys/arch/amd64/compile/EASYFSMOD_MP
cp "$CORE" $O/virtio_core_kmod.o
cd $O
grep -q 'virtio_core_kmod.o' Makefile || printf '\nOBJS+= virtio_core_kmod.o\n' >> Makefile
make -j4
ls -la $O/bsd
