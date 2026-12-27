#!/usr/bin/env bash
# Build the Windows evio-gpu display-only miniport driver (evio-gpu.sys, x86_64).
#
# The WDDM display-only miniport is derived from Microsoft's KMDOD sample
# (MS-PL, video/KMDOD in Windows-driver-samples) and drives the virtio-gpu
# 1af4:1050 function through the shared Rust core (virtio_gpu_* C ABI).
#
# Toolchain (no Visual Studio needed):
#   - clang-cl (LLVM 21) for the C/C++ objects
#   - GNU ld (x86_64-w64-mingw32-ld) for the final link.
#
#     lld-link must NOT be used for this driver: every lld-link variant of a
#     WDM/KMDOD driver we tried fails to start with error 487 (0x1E7, "Attempt
#     to access invalid address"); the same objects linked by GNU ld load fine.
#     GNU ld also leaves a COFF symbol table after the sections and points the
#     empty .bss section at the next section's file offset, both of which make
#     Windows CodeIntegrity compute a different image hash than the Authenticode
#     hash (device error 0x34 / 0xc0000428).  The python post-link step below
#     strips the symbol table, clears .bss PointerToRawData and packs the raw
#     sections contiguously (VirtualAddress is unchanged, so all references stay
#     valid), producing a normal MSVC-shaped driver image.
#
#   - WDK 10.0.26100 headers/import libs (Microsoft.Windows.WDK.x64 NuGet package)
#   - Windows SDK 10.0.26100 headers (Microsoft.Windows.SDK.CPP NuGet package)
#     merged into a flat -I directory (lower-case and original-case names).
#   - mingw-w64 GNU ld + its ntoskrnl/hal import libs (libntoskrnl.a, libhal.a)
#
# Env:
#   WDK_X     extracted WDK 10.0.26100 tree  (default /work/wdk/x)
#   WDK_INC   flat merged header dir         (default /work/wdk/inc)
#   CORE_A    Rust virtio core static lib    (default ../virtio_core_x86_64.a)
#   BUILTINS  clang builtins archive         (default /work/kmdod/build/builtins.lib)
#   MINGW_LIB mingw-w64 import lib directory (default /usr/x86_64-w64-mingw32/lib)
#
# Optional Authenticode signing (needed under test signing; the image must be
# signed with a leaf certificate carrying basicConstraints CA:FALSE and the Code
# Signing EKU, chained to a CA in the guest's Root store):
#   EVSIGN_CERT=leaf.cert.pem EVSIGN_KEY=leaf.key EVSIGN_CA=ca.cert.pem ./build.sh
set -euo pipefail
cd "$(dirname "$0")"

WDK_X="${WDK_X:-/work/wdk/x}"
WDK_INC="${WDK_INC:-/work/wdk/inc}"
CORE_A="${CORE_A:-../virtio_core_x86_64.a}"
BUILTINS="${BUILTINS:-/work/kmdod/build/builtins.lib}"
MINGW_LIB="${MINGW_LIB:-/usr/x86_64-w64-mingw32/lib}"
KM_LIB="$WDK_X/c/Lib/10.0.26100.0/km/x64"

ln -sf bdd.hxx BDD.hxx
ln -sf bdd_errorlog.hxx BDD_ErrorLog.hxx

FLAGS=(--target=x86_64-pc-windows-msvc -I. -I.. -I"$WDK_INC" -I../../common
	-D_WIN32_WINNT=0x0a00 -DNTDDI_VERSION=0x0A000000 -D_WIN64 -DAMD64 -D_AMD64_
	-D_KERNEL_MODE -DDBG=0 -fno-exceptions -fno-rtti -fno-stack-protector
	-mno-red-zone -fms-extensions -fms-compatibility -fdelayed-template-parsing
	-Wno-everything -std=c++17)

clang-cl "${FLAGS[@]}" -c evio_gpu_hw.c -Fo evio_gpu_hw.obj
for f in bdd bdd_ddi bdd_dmm bdd_util bltfuncs blthw memory; do
	clang-cl "${FLAGS[@]}" -c "$f.cxx" -Fo "$f.obj"
done

STUB_FLAGS=(--target=x86_64-pc-windows-msvc -I"$WDK_INC"
	-D_WIN32_WINNT=0x0a00 -DNTDDI_VERSION=0x0A000000 -D_WIN64 -DAMD64 -D_AMD64_ -D_KERNEL_MODE
	-fno-exceptions -fno-rtti -fno-stack-protector -mno-red-zone
	-fms-extensions -fms-compatibility -Wno-everything)
clang-cl "${STUB_FLAGS[@]}" -c gnu_stubs.c -Fo gnu_stubs.obj
x86_64-w64-mingw32-gcc -c guard_thunk.c -o guard_thunk.o -ffreestanding -mno-red-zone

# WDK displib.lib contains MSVC guard/retpoline sections (.retplne, .chks64) that GNU ld
# cannot place in an image; strip them from a scratch copy of the archive.
DISP_DIR="$(mktemp -d)"
trap 'rm -rf "$DISP_DIR"' EXIT
( cd "$DISP_DIR" && llvm-ar-21 x "$KM_LIB/displib.lib" ) 2>/dev/null || {
	# llvm-ar refuses members with drive-letter paths; GNU ar handles them
	( cd "$DISP_DIR" && x86_64-w64-mingw32-ar x "$KM_LIB/displib.lib" )
}
for o in "$DISP_DIR"/*.obj; do
	llvm-objcopy-21 --remove-section=.retplne --remove-section=.chks64 "$o" 2>/dev/null || true
done
( cd "$DISP_DIR" && llvm-ar-21 rcs displib_stripped.lib *.obj 2>/dev/null || x86_64-w64-mingw32-ar rcs displib_stripped.lib *.obj )

x86_64-w64-mingw32-ld -mi386pep --subsystem native --entry DriverEntry \
	-o evio-gpu.ld.sys \
	bdd.obj bdd_ddi.obj bdd_dmm.obj bdd_util.obj bltfuncs.obj blthw.obj memory.obj \
	evio_gpu_hw.obj gnu_stubs.obj guard_thunk.o \
	"$DISP_DIR/displib_stripped.lib" \
	"$CORE_A" "$MINGW_LIB/libntoskrnl.a" "$MINGW_LIB/libhal.a" "$BUILTINS"

python3 - evio-gpu.ld.sys evio-gpu.sys <<'PYEOF'
import struct, sys

src, dst = sys.argv[1], sys.argv[2]
b = bytearray(open(src, "rb").read())
e = struct.unpack_from("<I", b, 0x3c)[0]
assert b[e:e+4] == b"PE\0\0", "not a PE image"
opt = e + 24
size_hdr = struct.unpack_from("<I", b, opt + 60)[0]
nsec = struct.unpack_from("<H", b, e + 6)[0]
sh = e + 24 + struct.unpack_from("<H", b, e + 20)[0]

# Clear the COFF symbol table pointer/count (GNU ld writes a 200 KiB symbol table after
# the last section; CodeIntegrity does not hash it, so it breaks the image hash).
struct.pack_into("<I", b, e + 8, 0)
struct.pack_into("<I", b, e + 12, 0)

secs = []
for i in range(nsec):
    o = sh + i * 40
    vs, va, raw, ptr = struct.unpack_from("<IIII", b, o + 8)
    secs.append((i, vs, va, raw, ptr))

# Pack the raw data of the sections with raw data contiguously (removes the zero file hole
# left by .bss whose VirtualSize is ~1.6 MiB but SizeOfRawData is 0) and give .bss a zero
# PointerToRawData like MSVC does.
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
# Drop the certificate table entry and checksum (the signer adds them back).
struct.pack_into("<II", out, opt + 112 + 32, 0, 0)
struct.pack_into("<I", out, opt + 64, 0)
open(dst, "wb").write(out)
PYEOF
rm -f evio-gpu.ld.sys

if [ -n "${EVSIGN_CERT:-}" ] && [ -n "${EVSIGN_KEY:-}" ] && command -v osslsigncode >/dev/null; then
	ac=()
	[ -n "${EVSIGN_CA:-}" ] && ac=(-ac "$EVSIGN_CA")
	osslsigncode sign -certs "$EVSIGN_CERT" -key "$EVSIGN_KEY" "${ac[@]}" -n evio-gpu \
		-h sha256 -in evio-gpu.sys -out evio-gpu.signed.sys >/dev/null
	mv -f evio-gpu.signed.sys evio-gpu.sys
	echo "signed $PWD/evio-gpu.sys"
fi
rm -f *.obj *.o
echo "built $PWD/evio-gpu.sys"
