#!/usr/bin/env python3
"""Rewrite R_X86_64_PLT32 (type 4) relocations to R_X86_64_PC32 (type 2) in an ELF relocatable.

Solaris 11.4's krtld rejects R_AMD64_PLT32 relocations ("invalid kernel module relocation
type"); on x86-64 PLT32 is defined as the same 32-bit PC-relative calculation as PC32, so the
rewrite is a no-op at the instruction level. illumos accepts both.

Usage: patch-reloc.py input.ko output.ko
"""
import struct, sys

def main():
    if len(sys.argv) != 3:
        sys.exit("usage: patch-reloc.py input output")
    src, dst = sys.argv[1], sys.argv[2]
    d = bytearray(open(src, "rb").read())
    e_shoff = struct.unpack_from("<Q", d, 0x28)[0]
    e_shentsize = struct.unpack_from("<H", d, 0x3a)[0]
    e_shnum = struct.unpack_from("<H", d, 0x3c)[0]
    n = 0
    for i in range(e_shnum):
        off = e_shoff + i * e_shentsize
        sh_type = struct.unpack_from("<I", d, off + 4)[0]
        if sh_type != 4:  # SHT_RELA
            continue
        sh_offset = struct.unpack_from("<Q", d, off + 0x18)[0]
        sh_size = struct.unpack_from("<Q", d, off + 0x20)[0]
        sh_entsize = struct.unpack_from("<Q", d, off + 0x38)[0] or 24
        for j in range(sh_size // sh_entsize):
            eo = sh_offset + j * sh_entsize
            r_info = struct.unpack_from("<Q", d, eo + 8)[0]
            if (r_info & 0xffffffff) == 4:  # R_X86_64_PLT32
                struct.pack_into("<Q", d, eo + 8, ((r_info >> 32) << 32) | 2)
                n += 1
    open(dst, "wb").write(d)
    print("patch-reloc: rewrote %d PLT32 -> PC32 relocations" % n)

if __name__ == "__main__":
    main()
