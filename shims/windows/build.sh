#!/usr/bin/env bash
# Build the Windows NT WDM driver shim `evcore.sys` (x86_64 only) without the WDK.
#
# Requirements:
#   - mingw-w64 gcc (x86_64-w64-mingw32-gcc) with its DDK headers (ddk/wdm.h)
#     and import libraries (libntoskrnl.a, libhal.a)
#   - the Rust core built by ./build-rust.sh (virtio_core_x86_64.a)
#
# Only 64-bit targets are supported (Windows x64, ReactOS x64 nightly).
#
# Optional Authenticode signing (needed under testsigning: Windows test mode
# accepts a self-signed certificate, but the image must be signed):
#   EVSIGN_CERT=cert.pem EVSIGN_KEY=key.pem ./build.sh
set -euo pipefail
cd "$(dirname "$0")"

CC=x86_64-w64-mingw32-gcc
CFLAGS=(-D_WIN32_WINNT=0x0601 -DNTDDI_VERSION=0x06010000 -mno-red-zone
	-I/usr/x86_64-w64-mingw32/include/ddk)
LDFLAGS=(-Wl,--image-base=0x400000 -Wl,--dynamicbase -Wl,--high-entropy-va
	-Wl,--subsystem,native -Wl,-e,DriverEntry)

if [ ! -f virtio_core_x86_64.a ]; then
	./build-rust.sh
fi

"$CC" -c evcore.c -o evcore_x86_64.o \
	-ffreestanding -fno-stack-protector -fno-asynchronous-unwind-tables \
	-mno-stack-arg-probe -fno-builtin -O2 -w \
	-I../common "${CFLAGS[@]}"

# Link against the kernel import libs only.  libgcc supplies the 128/64-bit
# division helpers the Rust core pulls in; ntdll/msvcrt are NOT imported.
"$CC" -nostdlib -o evcore_x86_64.sys evcore_x86_64.o \
	virtio_core_x86_64.a -lntoskrnl -lhal -lgcc "${LDFLAGS[@]}"

# User-mode EVRP EXEC worker: a normal Win32 service that runs queued jobs with
# CreateProcessW + Job Object and streams output back over \Device\EvCoreExec.
if command -v x86_64-w64-mingw32-gcc >/dev/null; then
	x86_64-w64-mingw32-gcc -O2 -Wall -Wextra -I. -o evcore_exec.exe evcore_exec.c
	echo "built $PWD/evcore_exec.exe"
fi

if [ -n "${EVSIGN_CERT:-}" ] && [ -n "${EVSIGN_KEY:-}" ] && command -v osslsigncode >/dev/null; then
	osslsigncode sign -certs "$EVSIGN_CERT" -key "$EVSIGN_KEY" -n evcore \
		-h sha256 -in evcore_x86_64.sys -out evcore_x86_64.signed.sys >/dev/null
	mv -f evcore_x86_64.signed.sys evcore_x86_64.sys
	echo "signed $PWD/evcore_x86_64.sys"
fi
echo "built $PWD/evcore_x86_64.sys"
