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

CXXFLAGS=(-target x86_64-apple-darwin -mmacosx-version-min="$MIN" -fapple-kext
	-mno-red-zone -fno-stack-protector -fno-common -fno-rtti -fno-exceptions
	-D__APPLE__ -DKERNEL -DTARGET_OS_OSX -D__PRIVATE_SPI__
	-nostdinc++ -isysroot "$SDK" -I"$KINC" -I"$KINC/IOKit" -I"$KPRIV"
	-O2 -w)

# Build the Rust core (Mach-O staticlib) if it is not there yet.
if [ ! -f "$CORE_LIB" ]; then
	( cd ../.. && PATH="$HOME/.cargo/bin:$PATH" cargo +nightly build --release \
		--no-default-features --features freestanding \
		--target shims/darwin/darwin-kernel.json \
		-Z build-std=core,compiler_builtins -Z json-target-spec )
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

# Link the kext as an MH_BUNDLE (PureDarwin's kc-builder expects bundle layout;
# the SDK libSystem.tbd stub satisfies ld64's -lSystem check without adding a
# runtime dependency, and libkmod.a supplies _start/_stop).
"$LLD" -arch x86_64 -platform_version macos "$MIN" "$MIN" -bundle \
	-undefined dynamic_lookup -o evcore \
	evcore.o kmod_info.o "$CORE_LIB" \
	"$SDK/usr/lib/libkmod.a" -L"$SDK/usr/lib" -lSystem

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
