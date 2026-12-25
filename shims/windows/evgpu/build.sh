#!/usr/bin/env bash
# Build the Windows EvGpu display-only miniport driver (evgpu.sys, x86_64).
#
# The WDDM display-only miniport is derived from Microsoft's KMDOD sample
# (MS-PL, video/KMDOD in Windows-driver-samples) and drives the virtio-gpu
# 1af4:1050 function through the shared Rust core (virtio_gpu_* C ABI).
#
# Toolchain (no Visual Studio needed):
#   - clang-cl + lld-link (LLVM 21)
#   - WDK 10.0.26100 headers/import libs (Microsoft.Windows.WDK.x64 NuGet package)
#   - Windows SDK 10.0.26100 headers (Microsoft.Windows.SDK.CPP NuGet package)
#     merged into a flat -I directory (lower-case and original-case names).
#
# Env:
#   WDK_X   extracted WDK 10.0.26100 tree  (default /work/wdk/x)
#   WDK_INC flat merged header dir         (default /work/wdk/inc)
#   CORE_A  Rust virtio core static lib    (default ../virtio_core_x86_64.a)
#   BUILTINS clang builtins archive        (default /work/kmdod/build/builtins.lib)
set -euo pipefail
cd "$(dirname "$0")"

WDK_X="${WDK_X:-/work/wdk/x}"
WDK_INC="${WDK_INC:-/work/wdk/inc}"
CORE_A="${CORE_A:-../virtio_core_x86_64.a}"
BUILTINS="${BUILTINS:-/work/kmdod/build/builtins.lib}"
KM_LIB="$WDK_X/c/Lib/10.0.26100.0/km/x64"

ln -sf bdd.hxx BDD.hxx
ln -sf bdd_errorlog.hxx BDD_ErrorLog.hxx

FLAGS=(--target=x86_64-pc-windows-msvc -I. -I.. -I"$WDK_INC" -I../../common
	-D_WIN32_WINNT=0x0a00 -DNTDDI_VERSION=0x0A000000 -D_WIN64 -DAMD64 -D_AMD64_
	-D_KERNEL_MODE -DDBG=0 -fno-exceptions -fno-rtti -fno-stack-protector
	-mno-red-zone -fms-extensions -fms-compatibility -fdelayed-template-parsing
	-Wno-everything -std=c++17)

clang-cl "${FLAGS[@]}" -c evgpu_hw.c -Fo evgpu_hw.obj
for f in bdd bdd_ddi bdd_dmm bdd_util bltfuncs blthw memory; do
	clang-cl "${FLAGS[@]}" -c "$f.cxx" -Fo "$f.obj"
done

cat > sec.c <<'EOF'
#include <ntddk.h>
UINT64 __security_cookie = 0x2B992DDFA232ULL;
void __security_check_cookie(UINT64 c)
{
	if (c != __security_cookie)
		KeBugCheckEx(0x139, 0, c, 0, 0);
}
EOF
clang-cl --target=x86_64-pc-windows-msvc -I"$WDK_X/c/Include/10.0.26100.0/km" \
	-I"$WDK_X/c/Include/10.0.26100.0/km/crt" -I"$WDK_X/c/Include/10.0.26100.0/shared" \
	-I"$WDK_X/c/Include/10.0.26100.0/um" -I"$WDK_INC" \
	-D_WIN32_WINNT=0x0a00 -DNTDDI_VERSION=0x0A000000 -D_WIN64 -DAMD64 -D_AMD64_ -D_KERNEL_MODE \
	-fno-exceptions -fno-rtti -fno-stack-protector -mno-red-zone \
	-fms-extensions -fms-compatibility -Wno-everything -c sec.c -Fo sec.obj

lld-link /subsystem:native /entry:DriverEntry /nodefaultlib /out:evgpu.sys \
	bdd.obj bdd_ddi.obj bdd_dmm.obj bdd_util.obj bltfuncs.obj blthw.obj memory.obj \
	evgpu_hw.obj sec.obj "$CORE_A" \
	/libpath:"$KM_LIB" displib.lib ntoskrnl.lib hal.lib wdmsec.lib "$BUILTINS"

if [ -n "${EVSIGN_CERT:-}" ] && [ -n "${EVSIGN_KEY:-}" ] && command -v osslsigncode >/dev/null; then
	osslsigncode sign -certs "$EVSIGN_CERT" -key "$EVSIGN_KEY" -n evgpu \
		-h sha256 -in evgpu.sys -out evgpu.signed.sys >/dev/null
	mv -f evgpu.signed.sys evgpu.sys
	echo "signed $PWD/evgpu.sys"
fi
rm -f *.obj sec.c
echo "built $PWD/evgpu.sys"
