#!/usr/bin/env python3
"""Remove the native PureDarwin IOVirtIO* kexts from a prelinked kernel's __PRELINK_INFO.

The prelinked kernel (MH_FILESET) carries a plist in the __PRELINK_INFO segment listing
every kext (name, load address, size, IOKitPersonalities).  Even when kc-builder is asked
to skip IOVirtIOFamily/IOVirtIOGPU/IOVirtIONet/IOVirtIOBlock, other kexts' OSBundleLibraries
pull them back in.  The kernel only starts kexts through this prelink dictionary, so
dropping their entries here stops them from being loaded while evcore.kext's evio-blk /
evio-net / evio-gpu personalities take over the 0x104x / 0x105x / 0x106x PCI functions.

Usage: strip-virtio-prelink.py <in_kernel> <out_kernel>
"""
import plistlib, struct, sys

src, dst = sys.argv[1], sys.argv[2]
k = bytearray(open(src, "rb").read())
ncmds = struct.unpack_from("<I", k, 16)[0]
p = 32; pl_off = pl_fs = pl_hdr = 0
for _ in range(ncmds):
    cmd, sz = struct.unpack_from("<II", k, p)
    if cmd == 0x19:
        nm = k[p + 8:p + 24].split(b"\0")[0]
        vmaddr, vmsize, fo, fs = struct.unpack_from("<QQQQ", k, p + 24)
        if nm == b"__PRELINK_INFO":
            pl_hdr, pl_off, pl_fs = p, fo, fs
    p += sz
assert pl_fs, "__PRELINK_INFO not found"
d = plistlib.loads(k[pl_off:pl_off + pl_fs].rstrip(b"\0"))
lst = d["_PrelinkInfoDictionary"]
kept = [e for e in lst if "VirtIO" not in e.get("CFBundleIdentifier", "")]
print("prelink entries: %d -> %d" % (len(lst), len(kept)))
d["_PrelinkInfoDictionary"] = kept
out = plistlib.dumps(d, fmt=plistlib.FMT_XML)
assert len(out) <= pl_fs, "new plist too big for the __PRELINK_INFO slot"
k[pl_off:pl_off + pl_fs] = out + b"\0" * (pl_fs - len(out))
struct.pack_into("<Q", k, pl_hdr + 48, len(out))
open(dst, "wb").write(k)
print("wrote", dst)
