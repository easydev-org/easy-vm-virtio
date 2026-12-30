#!/usr/bin/env bash
# Build the Darwin / PureDarwin IOKit kext `evcore.kext` without an Xcode toolchain.
#
# Requirements:
#   - clang with Mach-O support and ld64.lld
#   - a Darwin SDK (MacOSX26.1.sdk; the PureDarwin image itself ships the same
#     Kernel.framework headers)
#   - the Rust virtio core built for x86_64-apple-darwin (Mach-O archive)
#
# Env:
#   DARWIN_SDK   SDK root (default /tmp/pd/sdk/MacOSX26.1.sdk)
#   MIN_MACOS    deployment target (default 10.13)
set -euo pipefail
cd "$(dirname "$0")"

SDK="${DARWIN_SDK:-/tmp/pd/sdk/MacOSX26.1.sdk}"
MIN="${MIN_MACOS:-10.13}"
KINC="$SDK/System/Library/Frameworks/Kernel.framework/Headers"
KPRIV="$SDK/System/Library/Frameworks/Kernel.framework/PrivateHeaders"
CORE_LIB="${CORE_LIB:-../../target/darwin-kernel/release/libvirtio_core.a}"
LLD="${LLD:-ld64.lld}"

# Prefer the PureDarwin family headers when present: they match the newer
# IONetworkingFamily/IOStorageFamily binaries in the kernel image (the 10.13
# SDK headers lack the methods those families export).
PD_SRC="${PD_SRC:-/tmp/pd-src/src/Kernel/Extensions}"
# merged header tree: newer PureDarwin family headers (IONetworkController with the
# extra virtual methods the IONetworkingFamily binary exports, PDDisplayModes.h) with
# the SDK's base headers as fallback.  The in-repo pd-headers/ is used by default so a
# clean build gets the correct EvioNetDriver vtable (a shorter vtable makes
# IONetworkInterface::notifyDriver call a _panic trampoline).
PD_INC_DIR="${PD_INC_DIR:-$PWD/pd-headers}"
PD_INC=()
if [ -d "$PD_INC_DIR" ]; then
	PD_INC=( -I"$PD_INC_DIR" )
elif [ -d "$PD_SRC/Network/IONetworkingFamily/include" ]; then
	PD_INC=( -I"$PD_SRC/Network/IONetworkingFamily/include" -I"$PD_SRC/Storage/IOStorageFamily/include" )
fi

# -Os: the prelinked kernel has a fixed 0x214000-byte slot for evcore (between
# PDEventFD and __PRELINK_INFO). With GPU code enabled the mapped __DATA ends
# exactly at 0x27a4000 (sGdma was trimmed to 128 entries to make it fit).
CXXFLAGS=(-target x86_64-apple-darwin -mmacosx-version-min="$MIN" -fapple-kext
	-mno-red-zone -fno-stack-protector -fno-common -fno-rtti -fno-exceptions
	-D__APPLE__ -DKERNEL -DTARGET_OS_OSX -D__PRIVATE_SPI__
	-D__exported= -D__exported_hidden= -D__kpi_deprecated\(x\)=
	-include evcore_compat.h
	-nostdinc++ -isysroot "$SDK" "${PD_INC[@]}" -I"$KINC" -I"$KINC/IOKit" -I"$KPRIV"
	-Os -w)

# Build the Rust core (Mach-O staticlib) if it is not there yet.
if [ ! -f "$CORE_LIB" ]; then
	( cd ../.. && PATH="$HOME/.cargo/bin:$PATH" cargo +nightly build --release \
		--no-default-features --features freestanding \
		--target shims/darwin/darwin-kernel.json \
		-Z build-std=core,alloc,compiler_builtins -Z json-target-spec )
fi

clang++ "${CXXFLAGS[@]}" -I../common -c evcore.cpp -o evcore.o

cat > kmod_info.c <<'EOF'
#include <mach/kmod.h>
extern kern_return_t _start(kmod_info_t *ki, void *data);
extern kern_return_t _stop(kmod_info_t *ki, void *data);
__attribute__((visibility("default"))) KMOD_EXPLICIT_DECL(org.easydev.driver.evcore, "1.0.0", _start, _stop)
__private_extern__ kmod_start_func_t *_realmain = 0;
__private_extern__ kmod_stop_func_t *_antimain = 0;
__private_extern__ int _kext_apple_cc = __APPLE_CC__;

/* The C++ static initializer for OSMetaClass registration calls
 * ___cxa_atexit; kexts are never unloaded, so accept and ignore it. */
__attribute__((visibility("default"))) int __cxa_atexit(void (*fn)(void *), void *arg, void *dso)
{
	(void)fn; (void)arg; (void)dso;
	return 0;
}

/* compiler_builtins in the Rust core references libm fma.  Kexts link
 * against the kernel only (no libSystem), so implement it locally with the
 * hardware FMA instruction.  fma(x, y, z) = x * y + z with one rounding. */
__attribute__((visibility("default"), noinline)) double fma(double x, double y, double z)
{
	__asm__ volatile ("vfmadd213sd %2, %1, %0" : "+x"(x) : "x"(y), "x"(z));
	return x;
}
EOF
clang -target x86_64-apple-darwin -mmacosx-version-min="$MIN" -mno-red-zone \
	-fno-stack-protector -fno-common -D__APPLE__ -DKERNEL -DTARGET_OS_OSX \
	-isysroot "$SDK" -I"$KINC" -w -c kmod_info.c -o kmod_info.o

# The kernel expects _start/_stop and the OSKextGetCurrent* helpers; provide
# them locally (plain -bundle links have no libkmod.a without the full SDK).
cat > libkmod_stub.c <<'EOF'
typedef int kern_return_t;
struct ev_kmod_info {
	struct ev_kmod_info *next;
	int info_version;
	unsigned int id;
	char name[64];
	char version[64];
};
extern struct ev_kmod_info kmod_info;
extern kern_return_t (*_realmain)(void *ki, void *data);
extern kern_return_t (*_antimain)(void *ki, void *data);

__attribute__((visibility("default"))) kern_return_t _start(void *ki, void *data)
{
	return _realmain ? _realmain(ki, data) : 0;
}
__attribute__((visibility("default"))) kern_return_t _stop(void *ki, void *data)
{
	return _antimain ? _antimain(ki, data) : 0;
}
__attribute__((visibility("default"))) const char *OSKextGetCurrentIdentifier(void)
{
	return (const char *)&kmod_info + 0x10;
}
__attribute__((visibility("default"))) const char *OSKextGetCurrentVersionString(void)
{
	return (const char *)&kmod_info + 0x50;
}
__attribute__((visibility("default"))) int OSKextGetCurrentLoadTag(void)
{
	return *(const int *)((const char *)&kmod_info + 0xc);
}
EOF
clang -target x86_64-apple-darwin -mmacosx-version-min="$MIN" -mno-red-zone \
	-fno-stack-protector -fno-common -nostdinc -w -c libkmod_stub.c -o libkmod_stub.o

# Link the kext as an MH_BUNDLE (PureDarwin's kc-builder expects bundle layout;
# the SDK libSystem.tbd stub satisfies ld64's -lSystem check without adding a
# runtime dependency).
"$LLD" -arch x86_64 -platform_version macos "$MIN" "$MIN" -bundle \
	-undefined dynamic_lookup -o evcore \
	evcore.o kmod_info.o libkmod_stub.o "$CORE_LIB" \
	-L"$SDK/usr/lib" -lSystem

# Keep the raw MH_BUNDLE with its dyld bind/rebase streams: PureDarwin's
# kc-builder links MH_BUNDLE kexts by interpreting those streams, and does
# not process the classic LC_DYSYMTAB external/local relocation tables.
cp evcore evcore.bundle

# ld64.lld only produces an MH_BUNDLE with dyld bind opcodes; real IOKit kexts
# (and OpenCore's injector / kmutil) are MH_KEXT_BUNDLE with classic external
# relocations.  macho2kext.py converts the bind streams into the
# LC_DYSYMTAB external relocation table and strips the dyld/platform load
# commands.
python3 macho2kext.py evcore

# Assemble the bundle.
rm -rf evcore.kext
mkdir -p evcore.kext/Contents/MacOS
cp evcore evcore.kext/Contents/MacOS/evcore
cp Info.plist evcore.kext/Contents/Info.plist
echo "built $PWD/evcore.kext"
