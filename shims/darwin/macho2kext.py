#!/usr/bin/env python3
"""Convert an ld64.lld x86_64 Mach-O bundle into a classic IOKit kext image.

ld64.lld writes external symbol references as a dyld bind / lazy-bind opcode
stream in LC_DYLD_INFO_ONLY, and adds LC_BUILD_VERSION, LC_FUNCTION_STARTS and
LC_DATA_IN_CODE.  Real kexts (Lilu, VirtualSMC, ...) instead are
MH_KEXT_BUNDLE with only segment/symtab/dysymtab/uuid load commands, and carry
their external references as classic relocation_info entries in the
LC_DYSYMTAB external-relocation table (extreloff/nextrel), with r_address
being the image-relative address of the pointer slot.

This script:
  1. parses the bind + weak-bind + lazy-bind and rebase opcode streams,
  2. creates an external relocation_info for each bind (r_address =
     vmaddr - image base, r_symbolnum = undefined symbol index, r_extern=1,
     r_length=3, r_type=X86_64_RELOC_UNSIGNED) and a local relocation_info
     for each rebased pointer (r_symbolnum = 1-based ordinal of the section
     containing the pointer's target), appended to __LINKEDIT,
  3. zeroes every bound pointer slot (classic relocations add the resolved
     symbol value to the slot) and drops undefined symbols that nothing binds
     (notably dyld_stub_binder, which only __stub_helper referenced),
  4. drops LC_DYLD_INFO_ONLY, LC_BUILD_VERSION, LC_FUNCTION_STARTS,
     LC_DATA_IN_CODE and LC_LOAD_DYLIB, clears the indirect symbol table and
     the reserved1 fields of pointer/stub sections,
  5. sets MH_KEXT_BUNDLE and updates the __LINKEDIT, LC_SYMTAB and
     LC_DYSYMTAB sizes.
"""
import struct
import sys

MH_MAGIC_64 = 0xFEEDFACF
MH_KEXT_BUNDLE = 0xB

LC_SEGMENT_64 = 0x19
LC_SYMTAB = 0x2
LC_DYSYMTAB = 0xB
LC_UUID = 0x1B
LC_LOAD_DYLIB = 0xC
LC_DYLD_INFO_ONLY = 0x80000022
LC_BUILD_VERSION = 0x24
LC_FUNCTION_STARTS = 0x26
LC_DATA_IN_CODE = 0x29

REBASE_OPCODE_MASK = 0xF0
REBASE_IMMEDIATE_MASK = 0x0F
REBASE_OPCODE_DONE = 0x00
REBASE_OPCODE_SET_TYPE_IMM = 0x10
REBASE_OPCODE_SET_SEGMENT_AND_OFFSET_ULEB = 0x20
REBASE_OPCODE_ADD_ADDR_ULEB = 0x30
REBASE_OPCODE_ADD_ADDR_IMM_SCALED = 0x40
REBASE_OPCODE_DO_REBASE_IMM_TIMES = 0x50
REBASE_OPCODE_DO_REBASE_ULEB_TIMES = 0x60
REBASE_OPCODE_DO_REBASE_ADD_ADDR_ULEB = 0x70
REBASE_OPCODE_DO_REBASE_ULEB_TIMES_SKIPPING_ULEB = 0x80

BIND_OPCODE_MASK = 0xF0
BIND_IMMEDIATE_MASK = 0x0F
BIND_OPCODE_DONE = 0x00
BIND_OPCODE_SET_DYLIB_ORDINAL_IMM = 0x10
BIND_OPCODE_SET_DYLIB_ORDINAL_ULEB = 0x20
BIND_OPCODE_SET_DYLIB_SPECIAL_IMM = 0x30
BIND_OPCODE_SET_SYMBOL_TRAILING_FLAGS_IMM = 0x40
BIND_OPCODE_SET_TYPE_IMM = 0x50
BIND_OPCODE_SET_ADDEND_SLEB = 0x60
BIND_OPCODE_SET_SEGMENT_AND_OFFSET_ULEB = 0x70
BIND_OPCODE_ADD_ADDR_ULEB = 0x80
BIND_OPCODE_DO_BIND = 0x90
BIND_OPCODE_DO_BIND_ADD_ADDR_ULEB = 0xA0
BIND_OPCODE_DO_BIND_ADD_ADDR_IMM_SCALED = 0xB0
BIND_OPCODE_DO_BIND_ULEB_TIMES_SKIPPING_ULEB = 0xC0


def uleb(data, pos):
    r = 0
    shift = 0
    while True:
        b = data[pos]
        pos += 1
        r |= (b & 0x7F) << shift
        if not (b & 0x80):
            return r, pos
        shift += 7


def sleb(data, pos):
    r = 0
    shift = 0
    while True:
        b = data[pos]
        pos += 1
        r |= (b & 0x7F) << shift
        shift += 7
        if not (b & 0x80):
            if b & 0x40:
                r |= -(1 << shift)
            return r, pos


def wrap64(v):
    v &= (1 << 64) - 1
    return v - (1 << 64) if v >= (1 << 63) else v


def parse_rebases(stream):
    seg = 0
    off = 0
    out = []
    i = 0
    while i < len(stream):
        b = stream[i]
        i += 1
        op = b & REBASE_OPCODE_MASK
        imm = b & REBASE_IMMEDIATE_MASK
        if op == REBASE_OPCODE_DONE:
            break
        elif op == REBASE_OPCODE_SET_TYPE_IMM:
            pass
        elif op == REBASE_OPCODE_SET_SEGMENT_AND_OFFSET_ULEB:
            seg = imm
            off, i = uleb(stream, i)
        elif op == REBASE_OPCODE_ADD_ADDR_ULEB:
            v, i = uleb(stream, i)
            off = wrap64(off + wrap64(v))
        elif op == REBASE_OPCODE_ADD_ADDR_IMM_SCALED:
            off += imm * 8
        elif op == REBASE_OPCODE_DO_REBASE_IMM_TIMES:
            for _ in range(imm):
                out.append((seg, off))
                off += 8
        elif op == REBASE_OPCODE_DO_REBASE_ULEB_TIMES:
            n, i = uleb(stream, i)
            for _ in range(n):
                out.append((seg, off))
                off += 8
        elif op == REBASE_OPCODE_DO_REBASE_ADD_ADDR_ULEB:
            out.append((seg, off))
            v, i = uleb(stream, i)
            off = wrap64(off + 8 + wrap64(v))
        elif op == REBASE_OPCODE_DO_REBASE_ULEB_TIMES_SKIPPING_ULEB:
            n, i = uleb(stream, i)
            skip, i = uleb(stream, i)
            for _ in range(n):
                out.append((seg, off))
                off += 8 + skip
        else:
            raise SystemExit("unknown rebase opcode %#x" % b)
    return out


def parse_binds(stream, lazy=False):
    seg = 0
    off = 0
    name = None
    out = []
    i = 0
    while i < len(stream):
        b = stream[i]
        i += 1
        op = b & BIND_OPCODE_MASK
        imm = b & BIND_IMMEDIATE_MASK
        if op == BIND_OPCODE_DONE:
            if lazy:
                continue
            break
        elif op in (BIND_OPCODE_SET_DYLIB_ORDINAL_IMM, BIND_OPCODE_SET_DYLIB_SPECIAL_IMM,
                    BIND_OPCODE_SET_TYPE_IMM):
            pass
        elif op == BIND_OPCODE_SET_DYLIB_ORDINAL_ULEB:
            _, i = uleb(stream, i)
        elif op == BIND_OPCODE_SET_SYMBOL_TRAILING_FLAGS_IMM:
            j = stream.index(b"\0", i)
            name = stream[i:j].decode()
            i = j + 1
        elif op == BIND_OPCODE_SET_ADDEND_SLEB:
            _, i = sleb(stream, i)
        elif op == BIND_OPCODE_SET_SEGMENT_AND_OFFSET_ULEB:
            seg = imm
            off, i = uleb(stream, i)
        elif op == BIND_OPCODE_ADD_ADDR_ULEB:
            v, i = uleb(stream, i)
            off = wrap64(off + wrap64(v))
        elif op == BIND_OPCODE_DO_BIND:
            out.append((seg, off, name))
            off += 8
        elif op == BIND_OPCODE_DO_BIND_ADD_ADDR_ULEB:
            out.append((seg, off, name))
            v, i = uleb(stream, i)
            off = wrap64(off + 8 + wrap64(v))
        elif op == BIND_OPCODE_DO_BIND_ADD_ADDR_IMM_SCALED:
            out.append((seg, off, name))
            off += 8 + imm * 8
        elif op == BIND_OPCODE_DO_BIND_ULEB_TIMES_SKIPPING_ULEB:
            count, i = uleb(stream, i)
            skip, i = uleb(stream, i)
            for _ in range(count):
                out.append((seg, off, name))
                off += 8 + skip
        else:
            raise SystemExit("unknown bind opcode %#x" % b)
    return out


def main():
    path = sys.argv[1]
    d = bytearray(open(path, "rb").read())
    magic, cputype, cpusubtype, filetype, ncmds, sizeofcmds, flags = struct.unpack_from("<IIIIIII", d, 0)
    if magic != MH_MAGIC_64:
        raise SystemExit("not a 64-bit Mach-O")

    segs = []
    cmds = []
    symtab = None
    dyld = None
    o = 32
    for _ in range(ncmds):
        cmd, cs = struct.unpack_from("<II", d, o)
        c = d[o:o + cs]
        cmds.append([cmd, c])
        if cmd == LC_SEGMENT_64:
            segname = c[8:24].split(b"\0")[0].decode()
            vmaddr, vmsize, fileoff, filesize, maxprot, initprot, nsects, sflags = struct.unpack_from("<QQQQIIII", c, 24)
            secs = []
            for i in range(nsects):
                so = 72 + i * 80
                addr, size = struct.unpack_from("<QQ", c, so + 32)
                secs.append((addr, addr + size))
            segs.append({'name': segname, 'vmaddr': vmaddr, 'vmsize': vmsize,
                         'fileoff': fileoff, 'filesize': filesize,
                         'cmd_index': len(cmds) - 1, 'sections': secs})
        elif cmd == LC_SYMTAB:
            symtab = list(struct.unpack_from("<IIII", c, 8))
        elif cmd == LC_DYLD_INFO_ONLY:
            dyld = list(struct.unpack_from("<10I", c, 8))
        o += cs

    if dyld is None:
        raise SystemExit("no LC_DYLD_INFO_ONLY")
    (rebase_off, rebase_size, bind_off, bind_size, weak_off, weak_size,
     lazy_off, lazy_size, export_off, export_size) = dyld

    binds = parse_binds(bytes(d[bind_off:bind_off + bind_size]))
    if weak_size:
        binds += parse_binds(bytes(d[weak_off:weak_off + weak_size]))
    if lazy_size:
        binds += parse_binds(bytes(d[lazy_off:lazy_off + lazy_size]), lazy=True)

    symoff, nsyms, stroff, strsize = symtab
    strtab = d[stroff:stroff + strsize]
    nundefsym = 0
    for ci, (cmd, c) in enumerate(cmds):
        if cmd == LC_DYSYMTAB:
            nundefsym = struct.unpack_from("<I", c, 8 + 5 * 4)[0]
    symindex = {}
    for i in range(nsyms):
        strx, ntype, nsect, ndesc, value = struct.unpack_from("<IBBHQ", d, symoff + i * 16)
        if (ntype & 0x0E) == 0:
            nm = strtab[strx:strtab.index(b"\0", strx)].decode()
            symindex[nm] = i

    # Undefined symbols that no bind references (notably dyld_stub_binder,
    # which only the dropped __stub_helper needs) must be removed from the
    # symbol table as well: OpenCore resolves every undefined nlist against
    # the kernel and fails the whole kext if one does not exist.
    bind_names = set(name for _, _, name in binds if name != 'dyld_stub_binder')
    drop_syms = set()
    for i in range(nsyms):
        strx, ntype, nsect, ndesc, value = struct.unpack_from("<IBBHQ", d, symoff + i * 16)
        if (ntype & 0x0E) == 0:
            nm = strtab[strx:strtab.index(b"\0", strx)].decode()
            if nm not in bind_names:
                drop_syms.add(i)

    # Dropped symbols are all undefined (the last nundefsym entries of the
    # nlist array); rewrite the table in place, which only shrinks it.
    if drop_syms:
        assert all(i >= nsyms - nundefsym for i in drop_syms)
        keep = [i for i in range(nsyms) if i not in drop_syms]
        remap = {old: new for new, old in enumerate(keep)}
        new_symtab = b"".join(bytes(d[symoff + i * 16:symoff + (i + 1) * 16]) for i in keep)
        d[symoff:symoff + len(new_symtab)] = new_symtab
        nsyms = len(keep)
        for ci, (cmd, c) in enumerate(cmds):
            if cmd == LC_SYMTAB:
                nc = bytearray(c)
                struct.pack_into("<I", nc, 12, nsyms)
                cmds[ci][1] = bytes(nc)
            elif cmd == LC_DYSYMTAB:
                nc = bytearray(c)
                struct.pack_into("<I", nc, 8 + 5 * 4, nundefsym - len(drop_syms))
                cmds[ci][1] = bytes(nc)
    else:
        remap = {i: i for i in range(nsyms)}

    image_base = segs[0]['vmaddr']
    extra = []
    missing = []
    for segi, off, name in binds:
        seg = segs[segi]
        addr = seg['vmaddr'] + off - image_base
        # Classic external relocations add the resolved symbol value to the
        # slot contents, so every slot must hold only its addend (0).  lld's
        # __la_symbol_ptr slots instead hold lazy stub_helper addresses.
        fileoff = seg['fileoff'] + off
        d[fileoff:fileoff + 8] = b'\0' * 8
        # dyld_stub_binder is only referenced by __stub_helper's __got slot.
        # In a kext every slot is resolved at load time via the external
        # relocation, so the lazy stub helper is never used.
        if name == 'dyld_stub_binder':
            continue
        idx = symindex.get(name)
        if idx is None:
            missing.append(name)
            continue
        extra.append((addr, remap.get(idx, idx)))
    if missing:
        raise SystemExit("unresolved binds: %r" % missing[:10])

    # map image-relative addresses to 1-based section ordinals for local relocations
    sec_addrs = []
    for seg in segs:
        for (a, e) in seg['sections']:
            sec_addrs.append((a - image_base, e - image_base))

    def sec_ordinal(addr):
        for n, (a, e) in enumerate(sec_addrs):
            if a <= addr < e:
                return n + 1
        return None

    rebases = parse_rebases(bytes(d[rebase_off:rebase_off + rebase_size]))
    local = []
    for segi, off in rebases:
        seg = segs[segi]
        addr = seg['vmaddr'] + off - image_base
        # The value stored in the pointer slot is the unslid target address.
        # Classic local relocations reference the section containing that
        # target (r_symbolnum = 1-based section ordinal), not the slot's own
        # section.  The addend is the pointer value minus the target section
        # base; we leave the value as-is so the linker can apply it.
        slot = seg['fileoff'] + (addr - (seg['vmaddr'] - image_base))
        target = struct.unpack_from("<Q", d, slot)[0]
        if target == 0:
            # Slot is an external (bind) pointer; it is relocated by its
            # external relocation entry, not by a local one.
            continue
        ordn = sec_ordinal(target)
        if ordn is None:
            raise SystemExit("rebase target outside sections: slot %#x value %#x" % (addr, target))
        local.append((addr, ordn))

    # append external + local relocation tables
    if len(d) % 4:
        d += b"\0" * (4 - len(d) % 4)
    reloff = len(d)
    for addr, idx in extra:
        # r_address (int32) | r_symbolnum:24 r_pcrel:1 r_length:2 r_extern:1 r_type:4
        info = (idx & 0xffffff) | (0 << 24) | (3 << 25) | (1 << 27) | (0 << 28)
        d += struct.pack("<II", addr, info)
    locreloff = len(d)
    for addr, ordn in local:
        info = (ordn & 0xffffff) | (0 << 24) | (3 << 25) | (0 << 27) | (0 << 28)
        d += struct.pack("<II", addr, info)
    while len(d) % 8:
        d += b"\0"

    # update __LINKEDIT
    for seg in segs:
        if seg['name'] == '__LINKEDIT':
            new_size = len(d) - seg['fileoff']
            ci = seg['cmd_index']
            nc = bytearray(cmds[ci][1])
            struct.pack_into("<Q", nc, 32, new_size)  # vmsize
            struct.pack_into("<Q", nc, 48, new_size)  # filesize
            cmds[ci][1] = bytes(nc)

    new_cmds = []
    for cmd, c in cmds:
        if cmd in (LC_DYLD_INFO_ONLY, LC_BUILD_VERSION, LC_FUNCTION_STARTS,
                   LC_DATA_IN_CODE, LC_LOAD_DYLIB):
            continue
        if cmd == LC_SEGMENT_64:
            nc = bytearray(c)
            nsects = struct.unpack_from("<I", nc, 64)[0]
            for i in range(nsects):
                so = 72 + i * 80
                secflags = struct.unpack_from("<I", nc, so + 64)[0]
                sectype = secflags & 0xFF
                # S_NON_LAZY_SYMBOL_POINTERS(6), S_LAZY_SYMBOL_POINTERS(7),
                # S_SYMBOL_STUBS(8): reserved1 is an indirect symbol table index.
                if sectype in (6, 7, 8):
                    struct.pack_into("<II", nc, so + 68, 0, 0)
            new_cmds.append([cmd, bytes(nc)])
            continue
        if cmd == LC_DYSYMTAB:
            nc = bytearray(c)
            struct.pack_into("<II", nc, 8 + 14 * 4, reloff, len(extra))
            struct.pack_into("<II", nc, 8 + 16 * 4, locreloff, len(local))
            # All pointer slots are resolved through the external relocations
            # above.  Drop the indirect symbol table (dyld lazy binding /
            # stub helper metadata): real kexts have none, and the kernel /
            # kmutil would otherwise try to bind dyld_stub_binder for the
            # __got slot that the stub helper uses.
            struct.pack_into("<II", nc, 8 + 12 * 4, 0, 0)
            new_cmds.append([cmd, bytes(nc)])
            continue
        new_cmds.append([cmd, c])

    blob = b"".join(c for _, c in new_cmds)
    struct.pack_into("<I", d, 12, MH_KEXT_BUNDLE)
    struct.pack_into("<II", d, 16, len(new_cmds), len(blob))
    d[32:32 + len(blob)] = blob
    if sizeofcmds > len(blob):
        d[32 + len(blob):32 + sizeofcmds] = b"\0" * (sizeofcmds - len(blob))
    open(path, "wb").write(d)
    print("macho2kext %s: binds=%d relocs=%d local=%d cmds=%d" % (path, len(binds), len(extra), len(local), len(new_cmds)))


if __name__ == "__main__":
    main()
