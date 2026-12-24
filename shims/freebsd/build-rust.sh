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
    virtio_blk_alloc_inst virtio_blk_free_inst virtio_blk_init_pci_inst virtio_blk_init_mmio_inst
    virtio_blk_capacity_inst virtio_blk_block_size_inst virtio_blk_features_inst
    virtio_blk_read_inst virtio_blk_write_inst virtio_blk_flush_inst virtio_blk_last_status_inst
    virtio_blk_shutdown_inst
    virtio_rng_init_pci virtio_rng_init virtio_rng_read virtio_rng_features virtio_rng_shutdown
    virtio_balloon_init_pci virtio_balloon_init virtio_balloon_features virtio_balloon_num_pages virtio_balloon_actual virtio_balloon_config_actual virtio_balloon_inflate virtio_balloon_deflate virtio_balloon_shutdown
    virtio_net_init_pci virtio_net_init virtio_net_features virtio_net_mac virtio_net_link_up virtio_net_tx virtio_net_rx virtio_net_shutdown
    virtio_net_alloc_inst virtio_net_free_inst virtio_net_init_pci_inst virtio_net_init_mmio_inst
    virtio_net_features_inst virtio_net_mac_inst virtio_net_link_up_inst
    virtio_net_tx_inst virtio_net_rx_inst virtio_net_shutdown_inst
    virtio_input_init_pci virtio_input_init virtio_input_features virtio_input_name virtio_input_evbits virtio_input_absinfo virtio_input_read virtio_input_wait virtio_input_shutdown
    virtio_p9_init_pci virtio_p9_init virtio_p9_features virtio_p9_tag virtio_p9_fid virtio_p9_version virtio_p9_attach virtio_p9_walk virtio_p9_lopen virtio_p9_read virtio_p9_write virtio_p9_getattr virtio_p9_clunk virtio_p9_statfs virtio_p9_shutdown
    virtio_scsi_init_pci virtio_scsi_init virtio_scsi_features virtio_scsi_max_sectors virtio_scsi_command virtio_scsi_test_unit_ready virtio_scsi_inquiry virtio_scsi_read_capacity virtio_scsi_read10 virtio_scsi_write10 virtio_scsi_sync_cache virtio_scsi_last_resp virtio_scsi_last_sense virtio_scsi_last_resid virtio_scsi_last_resp_raw virtio_scsi_shutdown
    virtio_gpu_init_pci virtio_gpu_init virtio_gpu_features virtio_gpu_display_info virtio_gpu_framebuffer_init virtio_gpu_width virtio_gpu_height virtio_gpu_stride virtio_gpu_framebuffer virtio_gpu_clear virtio_gpu_fill_rect virtio_gpu_flush virtio_gpu_shutdown
    virtio_snd_init_pci virtio_snd_init virtio_snd_features virtio_snd_counts virtio_snd_pcm_info virtio_snd_pcm_setup virtio_snd_pcm_start virtio_snd_pcm_release virtio_snd_pcm_write virtio_snd_play_silence virtio_snd_shutdown
    virtio_vsock_init_pci virtio_vsock_init virtio_vsock_features virtio_vsock_guest_cid virtio_vsock_state virtio_vsock_connect virtio_vsock_listen virtio_vsock_poll virtio_vsock_send virtio_vsock_recv virtio_vsock_wait virtio_vsock_last_pkt virtio_vsock_shutdown_stream virtio_vsock_shutdown
)
ARGS=()
for s in "${SYMS[@]}"; do
    ARGS+=(-u "$s")
done

"$LLD" -m elf_x86_64_fbsd --build-id=sha1 -r -o "$OUT" --gc-sections \
    "${ARGS[@]}" --start-group "$LIB" --end-group

echo "built $OUT"
