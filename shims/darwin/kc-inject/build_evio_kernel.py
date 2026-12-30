#!/usr/bin/env python3
"""Link new evcore (feat/evio) into the PureDarwin prelinked kernel and patch it in place.

The prelinked kernel has a fixed 0x214000 slot for evcore at fileoff 0x2478000 (between
PDEventFD and __PRELINK_INFO).  Our linked evcore is larger because of its __LINKEDIT, so
we drop __LINKEDIT, zero the BSS tail inside the slot, and shrink kmod_info.size to the
mapped extent (slot size) so the kernel's kext summary doesn't run into __PRELINK_INFO.
"""
import pathlib, re, struct, subprocess

W = pathlib.Path.home()/"work"  # contains darwin-kc/kernel.bin (orig PureDarwin prelinked kernel) and kc-tools/link_full
KC = W/"darwin-kc"
EVBUNDLE = pathlib.Path.home()/"easy-vm-virtio/shims/darwin/evcore.bundle"
SLOT = 0x214000
SLOT_OFF = 0x2478000
BASE = 0xffffff8002590000

out = KC/"evcore_linked_full.bin"
r = subprocess.run([str(W/"kc-tools"/"link_full"), str(KC/"kernel.bin"), str(EVBUNDLE),
                    hex(BASE), str(out), "0x23c2000", "0x244a000", "0x2469000"],
                   capture_output=True, text=True)
txt = r.stderr or ""
assert "linked:" in txt, txt[-2000:]
print([l for l in txt.splitlines() if "linked:" in l][-1])
assert "got" or True
d = bytearray(out.read_bytes())
ncmds = struct.unpack_from("<I", d, 16)[0]
# 1. kmod_info: find via symtab before we strip it
p = 32; symtab = None
for _ in range(ncmds):
    cmd, sz = struct.unpack_from("<II", d, p)
    if cmd == 2: symtab = struct.unpack_from("<IIII", d, p+8)
    p += sz
so, ns, st, ss = symtab
kmod = None
for i in range(ns):
    strx, nt, nsect, nd, nv = struct.unpack_from("<IBBHQ", d, so+i*16)
    if d[st+strx:d.find(b"\0", st+strx)] == b"_kmod_info":
        kmod = nv; break
assert kmod, "kmod_info not found"
koff = kmod - BASE
print("kmod_info:", hex(kmod), "offset in slot:", hex(koff))

# 2. locate __DATA filesize, and __LINKEDIT
p = 32; data_fo = data_fs = 0; linkedit_vm = 0
for _ in range(ncmds):
    cmd, sz = struct.unpack_from("<II", d, p)
    if cmd == 0x19:
        nm = d[p+8:p+24].split(b"\0")[0]
        vmaddr, vmsize, fo, fs = struct.unpack_from("<QQQQ", d, p+24)
        if nm == b"__DATA": data_fo, data_fs = fo, fs
        if nm == b"__LINKEDIT": linkedit_vm = vmaddr
    p += sz
assert data_fs, "no __DATA"

# 3. strip symtab/dysymtab relocs and __LINKEDIT, set flags MH_NOUNDEFS|MH_CHAINED_FIXUPS
p = 32
for _ in range(ncmds):
    cmd, sz = struct.unpack_from("<II", d, p)
    if cmd == 2: struct.pack_into("<IIII", d, p+8, 0, 0, 0, 0)
    if cmd == 0xb:
        v = list(struct.unpack_from("<18I", d, p+8))
        for i in (12, 13, 14, 15, 16, 17): v[i] = 0
        struct.pack_into("<18I", d, p+8, *v)
    if cmd == 0x19 and d[p+8:p+24].split(b"\0")[0] == b"__LINKEDIT":
        # keep vmaddr aligned with the end of __DATA, zero size
        struct.pack_into("<QQQQ", d, p+24, linkedit_vm, 0, SLOT, 0)
    p += sz
struct.pack_into("<I", d, 24, 0x80000001)

# 4. BSS tail (from end of __DATA filesize to slot end) must be zero
assert data_fo + data_fs <= SLOT, hex(data_fo + data_fs)
d[data_fo + data_fs:SLOT] = b"\0" * (SLOT - (data_fo + data_fs))
# 5. shrink kmod_info.size to slot extent, keep start/stop relocs
struct.pack_into("<Q", d, koff + 164, SLOT)
# verify start/stop are relocated (link_full does this)
for o in (180, 188):
    v = struct.unpack_from("<Q", d, koff + o)[0]
    assert BASE <= v < BASE + SLOT, (hex(o), hex(v))
d = d[:SLOT]
(KC/"evcore_new_trim.bin").write_bytes(d)

# 6. build plist info2 with the new evcore dict (from current Info.plist) and kmod addr
pl = (pathlib.Path.home()/"easy-vm-virtio/shims/darwin/Info.plist").read_text()
start = pl.find("<dict>") + len("<dict>"); end = pl.rfind("</dict>")
inner = "\n".join("\t\t\t"+l if l.strip() else l for l in pl[start:end].strip("\n").splitlines())
dict_xml = f'''\t\t<dict>
{inner}
\t\t\t<key>_PrelinkBundlePath</key>
\t\t\t<string>/System/Library/Extensions/evcore.kext</string>
\t\t\t<key>_PrelinkExecutableLoadAddr</key>
\t\t\t<integer size="64">{hex(BASE)}</integer>
\t\t\t<key>_PrelinkExecutableFileOffset</key>
\t\t\t<integer size="64">{hex(SLOT_OFF)}</integer>
\t\t\t<key>_PrelinkExecutableSize</key>
\t\t\t<integer size="64">{hex(SLOT)}</integer>
\t\t\t<key>_PrelinkExecutableSourceAddr</key>
\t\t\t<integer size="64">{hex(BASE)}</integer>
\t\t\t<key>_PrelinkKmodInfo</key>
\t\t\t<integer size="64">{hex(kmod)}</integer>
\t\t</dict>
'''
k = bytearray((KC/"kernel.bin").read_bytes())
info = k[0x268c000:0x268c000+0x305ab].decode("latin1")
key = "<key>CFBundleDevelopmentRegion</key>\n\t\t\t<string>English</string>\n\t\t\t<key>CFBundleExecutable</key>\n\t\t\t<string>evcore</string>"
ki = info.find(key); assert ki > 0
i = info.rfind("<dict>", 0, ki)
j = info.find("</dict>", info.find("_PrelinkKmodInfo", i)) + 7
info2 = info[:i] + dict_xml.rstrip("\n") + info[j:]
import plistlib; plistlib.loads(info2.rstrip("\x00").encode("latin1"))
assert len(info2) <= 0x31000
k[SLOT_OFF:0x268c000] = d
k[0x268c000:0x268c000+len(info2)] = info2.encode("latin1")
k[0x268c000+len(info2):0x26bd000] = b"\0"*(0x26bd000-0x268c000-len(info2))
p = 32
for _ in range(ncmds):
    cmd, sz = struct.unpack_from("<II", k, p)
    if cmd == 0x19 and k[p+8:p+24].split(b"\0")[0] == b"__PRELINK_INFO":
        struct.pack_into("<Q", k, p+48, len(info2))
    p += sz
(KC/"kernel_evio.bin").write_bytes(k)
print("wrote kernel_evio.bin (kmod size ->", hex(SLOT), ")")
