#!/usr/bin/env bash
# Build the Windows EvBlk StorPort miniport driver (evblk.sys, x86_64).
#
# Toolchain (same as ../evgpu): clang-cl for objects, GNU ld for the link,
# WDK 10.0.26100 headers + storport.lib import library, mingw-w64 ntoskrnl/hal.
set -euo pipefail
cd "$(dirname "$0")"

WDK_X="${WDK_X:-/work/wdk/x}"
WDK_INC="${WDK_INC:-/work/wdk/inc}"
CORE_A="${CORE_A:-../virtio_core_x86_64.a}"
BUILTINS="${BUILTINS:-/work/kmdod/build/builtins.lib}"
MINGW_LIB="${MINGW_LIB:-/usr/x86_64-w64-mingw32/lib}"
KM_LIB="$WDK_X/c/Lib/10.0.26100.0/km/x64"

FLAGS=(--target=x86_64-pc-windows-msvc -I. -I.. -I"$WDK_INC" -I../../common
	-D_WIN32_WINNT=0x0a00 -DNTDDI_VERSION=0x0A000000 -D_WIN64 -DAMD64 -D_AMD64_
	-D_KERNEL_MODE -DDBG=0 -fno-exceptions -fno-rtti -fno-stack-protector
	-mno-red-zone -fms-extensions -fms-compatibility -fdelayed-template-parsing
	-Wno-everything -std=c17)

clang-cl "${FLAGS[@]}" -c evblk.c -Fo evblk.obj
clang-cl "${FLAGS[@]}" -c evblk_hw.c -Fo evblk_hw.obj
clang-cl "${FLAGS[@]}" -c gnu_stubs.c -Fo gnu_stubs.obj
x86_64-w64-mingw32-gcc -c guard_thunk.c -o guard_thunk.o -ffreestanding -mno-red-zone

# Build a clean import library for storport.sys from the WDK archive symbols: the MSVC
# storport.lib also carries CRT/guard objects with relocations GNU ld cannot place.
if [ ! -f libstorport.a ]; then
	x86_64-w64-mingw32-nm "$KM_LIB/storport.lib" 2>/dev/null \
		| awk "/ I __imp_/ {print \$3}" | sed "s/^__imp_//" | sort -u > /tmp/storport_exports.txt
	{ echo "LIBRARY storport.sys"; echo "EXPORTS"; sed "s/^/  /" /tmp/storport_exports.txt; } > storport.def
	x86_64-w64-mingw32-dlltool -d storport.def -l libstorport.a
fi

x86_64-w64-mingw32-ld -mi386pep --subsystem native --entry DriverEntry \
	-o evblk.ld.sys \
	evblk.obj evblk_hw.obj gnu_stubs.obj guard_thunk.o \
	libstorport.a \
	"$CORE_A" "$MINGW_LIB/libntoskrnl.a" "$MINGW_LIB/libhal.a" "$BUILTINS"

python3 - evblk.ld.sys evblk.sys <<PYEOF
import struct, sys
src, dst = sys.argv[1], sys.argv[2]
b = bytearray(open(src, "rb").read())
e = struct.unpack_from("<I", b, 0x3c)[0]
assert b[e:e+4] == b"PE\0\0", "not a PE image"
opt = e + 24
size_hdr = struct.unpack_from("<I", b, opt + 60)[0]
nsec = struct.unpack_from("<H", b, e + 6)[0]
sh = e + 24 + struct.unpack_from("<H", b, e + 20)[0]
struct.pack_into("<I", b, e + 8, 0)
struct.pack_into("<I", b, e + 12, 0)
secs = []
for i in range(nsec):
    o = sh + i * 40
    vs, va, raw, ptr = struct.unpack_from("<IIII", b, o + 8)
    secs.append((i, vs, va, raw, ptr))
out = bytearray(b[:size_hdr])
pos = size_hdr
for i, vs, va, raw, ptr in sorted(secs, key=lambda s: s[4]):
    if raw == 0:
        continue
    out += b[ptr:ptr + raw]
    struct.pack_into("<I", out, sh + i * 40 + 20, pos)
    pos += raw
for i, vs, va, raw, ptr in secs:
    if raw == 0:
        struct.pack_into("<I", out, sh + i * 40 + 20, 0)
struct.pack_into("<II", out, opt + 112 + 32, 0, 0)
struct.pack_into("<I", out, opt + 64, 0)
open(dst, "wb").write(out)
PYEOF
rm -f evblk.ld.sys

if [ -n "${EVSIGN_CERT:-}" ] && [ -n "${EVSIGN_KEY:-}" ] && command -v osslsigncode >/dev/null; then
	ac=()
	[ -n "${EVSIGN_CA:-}" ] && ac=(-ac "$EVSIGN_CA")
	osslsigncode sign -certs "$EVSIGN_CERT" -key "$EVSIGN_KEY" "${ac[@]}" -n evblk \
		-h sha256 -in evblk.sys -out evblk.signed.sys >/dev/null
	mv -f evblk.signed.sys evblk.sys
	echo "signed $PWD/evblk.sys"
fi
echo "built $PWD/evblk.sys"
