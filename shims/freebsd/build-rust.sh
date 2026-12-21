#!/usr/bin/env bash
# Build the Rust virtio core into a single relocatable object for the FreeBSD kmod shim.
#
# The FreeBSD kernel module loader (link_elf_obj) understands a small set of x86-64 relocation
# types and no GOT/PLT, so the core is built with `-C relocation-model=static -C code-model=kernel`
# for a bare-metal target (x86_64-unknown-none + kernel code model) and linked with `ld.lld -r`
# together with the core/compiler_builtins rlibs from the nightly `build-std` sysroot.
#
# Output: shims/freebsd/virtio_core_kmod.o
#
# Requirements:
#   - nightly rustc with rust-src component (`rustup component add rust-src --toolchain nightly`)
#   - ld.lld (LLVM linker; FreeBSD's loader accepts ELF OSABI FreeBSD produced by
#     `-m elf_x86_64_fbsd`)
#
# Env:
#   TARGET_SPEC  path to the target spec JSON (default: target-spec.json next to this script)
#   RUSTC        rustc to use (default: rustc +nightly)
#   LLD          ld.lld (default: ld.lld)
set -euo pipefail
cd "$(dirname "$0")"

ROOT="$(cd ../.. && pwd)"
TARGET_SPEC="${TARGET_SPEC:-$PWD/target-spec.json}"
RUSTC="${RUSTC:-}"
LLD="${LLD:-ld.lld}"
OUT="$PWD/virtio_core_kmod.o"

if [ -z "$RUSTC" ]; then
    RUSTC="rustc +nightly"
fi
TARGET_TRIPLE="x86_64-fbsd-kmod"

# shellcheck disable=SC2086
( cd "$ROOT" && cargo +nightly build --release --no-default-features --features freestanding \
    --target "$TARGET_SPEC" -Z build-std=core,compiler_builtins -Z json-target-spec )
LIB="$ROOT/target/target-spec/release/libvirtio_core.a"

SYMS=(
    virtio_serial_init virtio_serial_init_pci virtio_serial_poll virtio_serial_poll_control
    virtio_serial_avail virtio_serial_read virtio_serial_write virtio_serial_port
    virtio_serial_shutdown virtio_rpc_init virtio_rpc_poll
    virtio_blk_init_pci virtio_blk_init virtio_blk_capacity virtio_blk_block_size
    virtio_blk_features virtio_blk_read virtio_blk_write virtio_blk_flush
    virtio_blk_last_status virtio_blk_shutdown
    virtio_rng_init_pci virtio_rng_init virtio_rng_read virtio_rng_features virtio_rng_shutdown
    virtio_balloon_init_pci virtio_balloon_init virtio_balloon_features virtio_balloon_num_pages virtio_balloon_actual virtio_balloon_config_actual virtio_balloon_inflate virtio_balloon_deflate virtio_balloon_shutdown
    virtio_net_init_pci virtio_net_init virtio_net_features virtio_net_mac virtio_net_link_up virtio_net_tx virtio_net_rx virtio_net_shutdown
)
ARGS=()
for s in "${SYMS[@]}"; do
    ARGS+=(-u "$s")
done

"$LLD" -m elf_x86_64_fbsd --build-id=sha1 -r -o "$OUT" --gc-sections \
    "${ARGS[@]}" --start-group "$LIB" --end-group

echo "built $OUT"
