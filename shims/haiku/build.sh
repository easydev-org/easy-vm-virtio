#!/usr/bin/env bash
# Build the Haiku kernel add-on `evcore` (legacy driver) without a Haiku toolchain.
#
# Requirements:
#   - clang with -target x86_64-unknown-haiku support (clang >= 15)
#   - Haiku source headers (HAIKU_HEADERS, default /tmp/haiku-src2/headers)
#   - ld.lld
#
# The add-on is linked against a symbol-version stub of the kernel
# (`KERNEL_BASE` version, SONAME objects/haiku/x86_64/release/system/kernel/kernel.so)
# just like Haiku's own kernel add-ons, so the kernel's ELF loader resolves every
# kernel symbol by name + version at load time.
#
# Env:
#   HAIKU_HEADERS  Haiku headers dir (default /tmp/haiku-src2/headers)
#   KERNEL_BIN     optional real kernel_x86_64 (used to collect the exported symbol names;
#                  default <HAIKU_HEADERS>/../kernel_x86_64 or /tmp/haiku_root/kernel_x86_64)
set -euo pipefail
cd "$(dirname "$0")"

H="${HAIKU_HEADERS:-/tmp/haiku-src2/headers}"
KERNEL="${KERNEL_BIN:-}"
if [ -z "$KERNEL" ]; then
	for cand in "$H/../kernel_x86_64" /tmp/haiku_root/kernel_x86_64 /tmp/haiku_kernel_built; do
		if [ -f "$cand" ]; then KERNEL="$cand"; break; fi
	done
fi
CLANG_INC="$(clang -print-resource-dir)/include"
CFLAGS=(-target x86_64-unknown-haiku -ffreestanding -fno-stack-protector -fno-builtin
	-mno-red-zone -fPIC -D_KERNEL_MODE -D__HAIKU__ -DARCH_x86_64 -nostdinc
	-isystem "$CLANG_INC"
	-I"$H" -I"$H/os" -I"$H/os/storage" -I"$H/os/device" -I"$H/os/drivers"
	-I"$H/os/kernel" -I"$H/os/support" -I"$H/posix" -I"$H/config" -I"$H/private" -I"$H/private/net" -I"$H/private/kernel" -I"$H/private/kernel/util" -I"$H/private/kernel/arch/x86"
	-O2 -Wall)

# Always rebuild the Rust core object: it is the shared core linked into this add-on and must
# match the current crates/virtio-core (e.g. evio-channel / evio-shmem symbols).
PATH="$HOME/.cargo/bin:$PATH" ./build-rust.sh

clang "${CFLAGS[@]}" -I../common -c evcore.c -o evcore.o

# Collect the kernel symbols referenced by evcore.o + virtio_core_kmod.o.
if [ -n "$KERNEL" ] && [ -f "$KERNEL" ]; then
	nm -D --defined-only "$KERNEL" | awk '{print $3}' | sed 's/@@.*//' | sort -u > kernel_syms.txt
else
	echo "build.sh: no kernel binary found; using the fixed symbol list" >&2
	printf '%s\n' area_for create_area delete_area dprintf get_memory_map get_module \
		memcmp memcpy memmove memset put_module snooze strcmp strcpy strlen strncmp snprintf \
		system_time vsnprintf map_physical_memory > kernel_syms.txt
fi

# Keep only the symbols actually referenced by the add-on.
{ nm -u evcore.o; nm -u virtio_core_kmod.o; } | awk '{print $2}' | sort -u > needed.txt
sort -u kernel_syms.txt > kernel_syms.sorted
comm -12 kernel_syms.sorted needed.txt > used.txt

python3 - <<'PY'
with open("used.txt") as f:
    syms = [l.strip() for l in f if l.strip()]
with open("kernel_stub.c", "w") as f:
    f.write("/* generated: Haiku kernel symbol stub for linking kernel add-ons */\n")
    for s in syms:
        f.write("void %s(void) {}\n" % s)
with open("kernel.ver", "w") as f:
    f.write("KERNEL_BASE {\n\tglobal:\n\t\t*;\n};\n")
PY
clang -target x86_64-unknown-haiku -ffreestanding -fPIC -fno-builtin -D_KERNEL_MODE -O2 \
	-nostdinc -c kernel_stub.c -o kernel_stub.o
ld.lld -m elf_x86_64 -shared -nostdlib -Bsymbolic --hash-style=sysv \
	--version-script=kernel.ver \
	-soname=objects/haiku/x86_64/release/system/kernel/kernel.so \
	-o kernel.so kernel_stub.o

# Link the add-on. Haiku's kernel ELF loader relocates add-ons with RELA.
ld.lld -m elf_x86_64 -shared -nostdlib -Bsymbolic -Bsymbolic-functions \
	--hash-style=sysv -z noseparate-code -z norelro --no-rosegment \
	-z max-page-size=0x1000 -soname=evcore \
	-o evcore evcore.o virtio_core_kmod.o kernel.so
echo "built $PWD/evcore"
readelf -rW evcore | awk '/R_X86_64_/ {print $3}' | sort | uniq -c
