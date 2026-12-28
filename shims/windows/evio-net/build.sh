#!/usr/bin/env bash
# Build the Windows evio-net NDIS 6.x miniport driver (evio-net.sys, x86_64).
#
# Toolchain (same as ../evio-blk and ../evio-gpu):
#   - clang-cl for the C objects (WDK 10.0.26100 headers; NDIS headers need
#     NDIS_MINIPORT_DRIVER / NDIS630_MINIPORT / NDIS_WDM defined and the
#     shared WDK header dir on the include path)
#   - GNU ld (x86_64-w64-mingw32-ld) for the link
#   - a clean import library for ndis.sys built with dlltool from WDK ndis.lib
#   - mingw-w64 libntoskrnl.a / libhal.a and ../virtio_core_x86_64.a
#
# The post-link step strips the COFF symbol table, zeroes .bss PointerToRawData
# and packs raw sections contiguously so Windows CodeIntegrity hashes the same
# bytes as Authenticode (see ../evio-blk/README.md).
set -euo pipefail
cd "$(dirname "$0")"

WDK_X="${WDK_X:-/work/wdk/x}"
WDK_INC="${WDK_INC:-/work/wdk/inc}"
WDK_SHARED="${WDK_SHARED:-/work/wdk/sdkhdr/c/Include/10.0.26100.0/shared}"
WDK_KM="${WDK_KM:-/work/wdk/x/c/Include/10.0.26100.0/km}"
CORE_A="${CORE_A:-../virtio_core_x86_64.a}"
BUILTINS="${BUILTINS:-/work/kmdod/build/builtins.lib}"
MINGW_LIB="${MINGW_LIB:-/usr/x86_64-w64-mingw32/lib}"
KM_LIB="$WDK_X/c/Lib/10.0.26100.0/km/x64"

FLAGS=(--target=x86_64-pc-windows-msvc -I. -I.. -I"$WDK_INC" -I"$WDK_SHARED" -I"$WDK_KM" -I../../common
	-D_WIN32_WINNT=0x0a00 -DNTDDI_VERSION=0x0A000000 -D_WIN64 -DAMD64 -D_AMD64_
	-D_KERNEL_MODE -DDBG=0 -fno-exceptions -fno-rtti -fno-stack-protector
	-mno-red-zone -fms-extensions -fms-compatibility -fdelayed-template-parsing
	-Wno-everything -std=c17)

# WDK shared headers need the case-insensitive alias WlanTypes.h -> wlantypes.h.
[ -e "$WDK_INC/WlanTypes.h" ] || ln -sf wlantypes.h "$WDK_INC/WlanTypes.h"

clang-cl "${FLAGS[@]}" -c evio_net.c -Fo evio_net.obj
clang-cl "${FLAGS[@]}" -c evio_net_hw.c -Fo evio_net_hw.obj
clang-cl "${FLAGS[@]}" -c gnu_stubs.c -Fo gnu_stubs.obj
x86_64-w64-mingw32-gcc -c guard_thunk.c -o guard_thunk.o -ffreestanding -mno-red-zone

# Clean import library for ndis.sys (WDK ndis.lib also carries CRT/guard objects).
if [ ! -f libndis.a ]; then
	x86_64-w64-mingw32-nm "$KM_LIB/ndis.lib" 2>/dev/null \
		| awk '/ I __imp_/ {print $3}' | sed 's/^__imp_//' | sort -u > /tmp/ndis_exports.txt
	{ echo "LIBRARY ndis.sys"; echo "EXPORTS"; sed 's/^/  /' /tmp/ndis_exports.txt; } > ndis.def
	x86_64-w64-mingw32-dlltool -d ndis.def -l libndis.a
fi

x86_64-w64-mingw32-ld -mi386pep --subsystem native --entry DriverEntry \
	-o evio-net.ld.sys \
	evio_net.obj evio_net_hw.obj gnu_stubs.obj guard_thunk.o \
	libndis.a \
	"$CORE_A" "$MINGW_LIB/libntoskrnl.a" "$MINGW_LIB/libhal.a" "$BUILTINS"

python3 - evio-net.ld.sys evio-net.sys <<'PYEOF'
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
rm -f evio-net.ld.sys evio_net.obj evio_net_hw.obj gnu_stubs.obj guard_thunk.o

if [ -n "${EVSIGN_CERT:-}" ] && [ -n "${EVSIGN_KEY:-}" ] && command -v osslsigncode >/dev/null; then
	ac=()
	[ -n "${EVSIGN_CA:-}" ] && ac=(-ac "$EVSIGN_CA")
	osslsigncode sign -certs "$EVSIGN_CERT" -key "$EVSIGN_KEY" "${ac[@]}" -n evio-net \
		-h sha256 -in evio-net.sys -out evio-net.signed.sys >/dev/null
	mv -f evio-net.signed.sys evio-net.sys
	echo "signed $PWD/evio-net.sys"
fi
echo "built $PWD/evio-net.sys"
