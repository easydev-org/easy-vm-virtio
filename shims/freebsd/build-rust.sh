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
    --target "$TARGET_SPEC" -Z build-std=core,alloc,compiler_builtins -Z json-target-spec )
LIB="$ROOT/target/target-spec/release/libvirtio_core.a"

SYMS=(
    virtio_serial_init virtio_serial_init_pci virtio_serial_poll virtio_serial_poll_control
    evio_channel_init_pci evio_channel_init evio_channel_features evio_channel_state evio_channel_connect evio_channel_poll evio_channel_send evio_channel_recv evio_channel_last_frame evio_channel_shutdown_stream evio_channel_shutdown
    evio_ctrl_init evio_ctrl_negotiated evio_ctrl_caps evio_ctrl_last_op evio_ctrl_set_hotplug
    evio_shmem_init_pci evio_shmem_init evio_shmem_features evio_shmem_base evio_shmem_size evio_shmem_notify evio_shmem_notify_batch evio_shmem_sync evio_shmem_shutdown evio_shmem_win_init evio_shmem_win_produce_g2h evio_shmem_win_consume_h2g evio_shmem_use_as_dma
    virtio_rpc_poll_evio
    virtio_serial_avail virtio_serial_read virtio_serial_write virtio_serial_port
    virtio_serial_read_port virtio_serial_write_port virtio_serial_poll_port virtio_serial_port_open virtio_serial_shutdown virtio_rpc_init virtio_rpc_poll
    virtio_blk_init_pci virtio_blk_init virtio_blk_capacity virtio_blk_block_size
    virtio_blk_features virtio_blk_read virtio_blk_write virtio_blk_flush
    virtio_blk_last_status virtio_blk_shutdown
    virtio_blk_alloc_inst virtio_blk_free_inst virtio_blk_init_pci_inst virtio_blk_init_mmio_inst
    virtio_blk_capacity_inst virtio_blk_block_size_inst virtio_blk_features_inst
    virtio_blk_read_inst virtio_blk_write_inst virtio_blk_flush_inst virtio_blk_last_status_inst virtio_blk_max_chunk virtio_blk_read_batch virtio_blk_write_batch virtio_blk_read_batch_inst virtio_blk_write_batch_inst virtio_blk_submit_async virtio_blk_submit_async_inst virtio_blk_poll_async_inst virtio_blk_wait_async_inst virtio_blk_read_sg virtio_blk_write_sg virtio_blk_read_sg_inst virtio_blk_read_sg_vol_inst virtio_blk_write_sg_vol_inst virtio_blk_submit_sg_vol_async_inst virtio_blk_poll_sg_vol_inst virtio_blk_poll_sg_vol_batch_inst virtio_blk_write_sg_inst virtio_blk_discard virtio_blk_write_zeroes virtio_blk_discard_inst virtio_blk_write_zeroes_inst
    virtio_blk_read_vol_inst virtio_blk_write_vol_inst virtio_blk_flush_vol_inst
    virtio_blk_shutdown_inst
    virtio_blk_bench virtio_rng_bench virtio_net_bench virtio_gpu_bench virtio_snd_bench
    virtio_rng_alloc_inst virtio_rng_free_inst virtio_rng_init_pci_inst virtio_rng_init_mmio_inst virtio_rng_read_inst virtio_rng_submit_inst virtio_rng_poll_inst virtio_rng_inflight_inst virtio_rng_features_inst virtio_rng_shutdown_inst
    virtio_balloon_init_pci virtio_balloon_init virtio_balloon_features virtio_balloon_num_pages virtio_balloon_actual virtio_balloon_config_actual virtio_balloon_inflate virtio_balloon_deflate virtio_balloon_shutdown
    virtio_net_alloc_inst virtio_net_free_inst virtio_net_init_pci_inst virtio_net_init_mmio_inst virtio_net_features_inst virtio_net_mac_inst virtio_net_link_up_inst virtio_net_tx_inst virtio_net_rx_inst virtio_net_tx_post_inst virtio_net_tx_poll_inst virtio_net_tx_post_batch_inst virtio_net_tx_kick_inst virtio_net_shutdown_inst
    virtio_input_init_pci virtio_input_init virtio_input_features virtio_input_name virtio_input_evbits virtio_input_absinfo virtio_input_read virtio_input_wait virtio_input_ack_irq virtio_input_shutdown virtio_input_ack_irq_inst virtio_input_alloc_inst virtio_input_free_inst virtio_input_init_pci_inst virtio_input_init_mmio_inst virtio_input_features_inst virtio_input_name_inst virtio_input_devids_inst virtio_input_evbits_inst virtio_input_absinfo_inst virtio_input_read_inst virtio_input_wait_inst virtio_input_shutdown_inst
    virtio_gpu_init_pci virtio_gpu_init virtio_gpu_features virtio_gpu_display_info virtio_gpu_framebuffer_init virtio_gpu_framebuffer_init_noscanout virtio_gpu_resize virtio_gpu_display_add virtio_gpu_display_remove virtio_gpu_display_flush virtio_gpu_display_fb virtio_gpu_width virtio_gpu_height virtio_gpu_stride virtio_gpu_framebuffer virtio_gpu_framebuffer_phys virtio_gpu_clear virtio_gpu_fill_rect virtio_gpu_flush virtio_gpu_flush_rect virtio_gpu_submit_raw virtio_gpu_flush_rect_async virtio_gpu_cmd_kick virtio_gpu_cmd_poll virtio_gpu_inflight virtio_gpu_shutdown
    virtio_snd_alloc_inst virtio_snd_free_inst virtio_snd_init_pci_inst virtio_snd_init_mmio_inst virtio_snd_features_inst virtio_snd_counts_inst virtio_snd_pcm_info_inst virtio_snd_pcm_setup_inst virtio_snd_pcm_start_inst virtio_snd_pcm_release_inst virtio_snd_pcm_write_inst virtio_snd_play_silence_inst virtio_snd_pcm_submit_inst virtio_snd_pcm_enqueue_inst virtio_snd_pcm_kick_inst virtio_snd_poll_inst virtio_snd_inflight_inst virtio_snd_shutdown_inst
)
ARGS=()
for s in "${SYMS[@]}"; do
    ARGS+=(-u "$s")
done

"$LLD" -m elf_x86_64_fbsd --build-id=sha1 -r -o "$OUT" --gc-sections \
    "${ARGS[@]}" --start-group "$LIB" --end-group

echo "built $OUT"
