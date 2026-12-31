/*
 * Shared C ABI and small inline helpers for the per-OS evcore shims.
 *
 * Everything that is identical across OSes lives here: the C ABI structs exported by the Rust
 * core (virtio-core), default MMIO accessors, the bump DMA allocator, path copying, and the
 * virtio-blk self-test. Each shim only keeps its OS-specific glue (PCI/BAR/DMA setup, VFS
 * callbacks, threading, logging).
 */
#ifndef EVCORE_ABI_H
#define EVCORE_ABI_H

/* Types (uint8_t/uint16_t/uint32_t/uint64_t/size_t) come from the OS headers each shim
 * includes before this file. */

/* ---- C ABI exported by libvirtio_core.a (Rust core) ---- */

struct DmaBuf {
	uint8_t *virt;
	uint64_t dma;
	size_t len;
};

struct HalTable {
	void *ctx;
	uint8_t (*mmio_read8)(void *, size_t);
	void (*mmio_write8)(void *, size_t, uint8_t);
	uint16_t (*mmio_read16)(void *, size_t);
	void (*mmio_write16)(void *, size_t, uint16_t);
	uint32_t (*mmio_read32)(void *, size_t);
	void (*mmio_write32)(void *, size_t, uint32_t);
	uint32_t (*pci_read_config)(void *, uint16_t, uint8_t);
	void (*pci_write_config)(void *, uint16_t, uint8_t, uint32_t);
	int (*dma_alloc)(void *, size_t, size_t, struct DmaBuf *);
	void (*dma_free)(void *, const struct DmaBuf *);
	void (*dma_sync_for_device)(void *, const struct DmaBuf *);
	void (*dma_sync_for_cpu)(void *, const struct DmaBuf *);
	uint64_t (*now_us)(void *);
	void (*delay_us)(void *, uint32_t);
	size_t (*page_size)(void *);
	void (*log)(void *, uint8_t, const uint8_t *, size_t);
};

struct BarMap {
	size_t bases[6];
};

struct EvrpStr {
	const uint8_t *p;
	size_t len;
};

struct FileOpsTable {
	void *ctx;
	int32_t (*read_file)(void *, const uint8_t *, size_t, uint64_t, uint8_t *, size_t);
	int32_t (*write_file)(void *, const uint8_t *, size_t, uint64_t, const uint8_t *, size_t);
	int32_t (*stat_file)(void *, const uint8_t *, size_t, uint64_t *, uint32_t *, uint64_t *, uint8_t *, uint8_t *);
	int32_t (*list_dir)(void *, const uint8_t *, size_t, uint8_t *, size_t);
	int32_t (*delete_file)(void *, const uint8_t *, size_t, uint8_t);
	int32_t (*proc_spawn)(void *, const uint8_t *, size_t, const struct EvrpStr *, size_t,
	    const uint8_t *, size_t, const struct EvrpStr *, size_t, uint32_t, uint64_t *);
	int32_t (*proc_poll)(void *, uint64_t, uint8_t *, size_t, size_t *, uint8_t *, size_t, size_t *,
	    uint8_t *, int32_t *, int32_t *);
	int32_t (*proc_kill)(void *, uint64_t);
	int32_t (*shutdown)(void *, uint8_t);
	int32_t (*set_display)(void *, uint32_t, uint32_t);
	/* evio extensions (EVRP kind 15-19) */
	int32_t (*gpu_fps)(void *, uint32_t fps);
	int32_t (*display_add)(void *, uint32_t scanout, uint32_t width, uint32_t height);
	int32_t (*display_remove)(void *, uint32_t scanout);
	int32_t (*snd_params)(void *, uint32_t rate_hz, uint32_t bits, uint32_t channels);
	int32_t (*input_rate)(void *, uint32_t hz);
};

extern int32_t virtio_serial_init(const struct HalTable *hal, size_t base);
extern int32_t virtio_serial_init_pci(const struct HalTable *hal, const struct BarMap *bars);
extern int32_t virtio_serial_poll_control(void);
extern void virtio_serial_poll(void);
extern int32_t virtio_serial_avail(void);
extern int32_t virtio_serial_read(uint8_t *buf, size_t len);
extern int32_t virtio_serial_write(const uint8_t *buf, size_t len);
extern int32_t virtio_serial_port(void);
extern int32_t virtio_serial_read_port(uint32_t port, uint8_t *buf, size_t len);
extern int32_t virtio_serial_write_port(uint32_t port, const uint8_t *buf, size_t len);
extern int32_t virtio_serial_write_port_nokick(uint32_t port, const uint8_t *buf, size_t len);
extern void virtio_serial_kick_port(uint32_t port);
extern void virtio_serial_poll_port(uint32_t port);
extern int32_t virtio_serial_port_open(uint32_t port);
extern void virtio_serial_shutdown(void);
extern int32_t virtio_rpc_init(const struct FileOpsTable *ops, const uint8_t *os_name,
    const uint8_t *version);
extern int32_t virtio_rpc_poll(void);
extern void virtio_rpc_set_token(const uint8_t *token);

extern int32_t virtio_rng_alloc_inst(void);
extern void virtio_rng_free_inst(int32_t inst);
extern int32_t virtio_rng_init_pci_inst(int32_t inst, const struct HalTable *hal, const struct BarMap *bars);
extern int32_t virtio_rng_init_mmio_inst(int32_t inst, const struct HalTable *hal, size_t base);
extern int32_t virtio_rng_read_inst(int32_t inst, uint8_t *buf, size_t len);
extern int32_t virtio_rng_submit_inst(int32_t inst);
extern int32_t virtio_rng_poll_inst(int32_t inst, uint8_t *buf, size_t len);
extern int32_t virtio_rng_inflight_inst(int32_t inst);
extern uint64_t virtio_rng_features_inst(int32_t inst);
extern void virtio_rng_shutdown_inst(int32_t inst);

extern int32_t virtio_balloon_init_pci(const struct HalTable *hal, const struct BarMap *bars);
extern int32_t virtio_balloon_init(const struct HalTable *hal, size_t base);
extern uint64_t virtio_balloon_features(void);
extern uint32_t virtio_balloon_num_pages(void);
extern uint32_t virtio_balloon_actual(void);
extern uint32_t virtio_balloon_config_actual(void);
extern int32_t virtio_balloon_inflate(const uint32_t *pfns, size_t count);
extern int32_t virtio_balloon_deflate(const uint32_t *pfns, size_t count);
extern void virtio_balloon_shutdown(void);

extern int32_t virtio_net_alloc_inst(void);
extern void virtio_net_free_inst(int32_t inst);
extern int32_t virtio_net_init_pci_inst(int32_t inst, const struct HalTable *hal, const struct BarMap *bars);
extern int32_t virtio_net_init_mmio_inst(int32_t inst, const struct HalTable *hal, size_t base);
extern uint64_t virtio_net_features_inst(int32_t inst);
extern int32_t virtio_net_mac_inst(int32_t inst, uint8_t *out);
extern int32_t virtio_net_link_up_inst(int32_t inst);
extern int32_t virtio_net_tx_inst(int32_t inst, const uint8_t *frame, size_t len);
extern int32_t virtio_net_tx_post_inst(int32_t inst, const uint8_t *frame, size_t len);
extern int32_t virtio_net_tx_poll_inst(int32_t inst);
extern int32_t virtio_net_rx_inst(int32_t inst, uint8_t *buf, size_t len);
extern int32_t virtio_net_tx_post_batch_inst(int32_t inst, const uint8_t *frame, size_t len);
extern int32_t virtio_net_tx_kick_inst(int32_t inst);
extern void virtio_net_shutdown_inst(int32_t inst);

extern int32_t virtio_blk_init_pci(const struct HalTable *hal, const struct BarMap *bars);
extern uint64_t virtio_blk_capacity(void);
extern uint32_t virtio_blk_block_size(void);
extern uint64_t virtio_blk_features(void);
extern int32_t virtio_blk_read(uint64_t sector, uint8_t *buf, size_t len);
extern int32_t virtio_blk_write(uint64_t sector, const uint8_t *buf, size_t len);
extern int32_t virtio_blk_flush(void);
extern uint8_t virtio_blk_last_status(void);
extern void virtio_blk_shutdown(void);
extern int32_t virtio_blk_alloc_inst(void);
extern void virtio_blk_free_inst(int32_t inst);
extern int32_t virtio_blk_init_pci_inst(int32_t inst, const struct HalTable *hal, const struct BarMap *bars);
extern int32_t virtio_blk_init_mmio_inst(int32_t inst, const struct HalTable *hal, size_t base);
extern uint64_t virtio_blk_capacity_inst(int32_t inst);
extern uint32_t virtio_blk_block_size_inst(int32_t inst);
extern uint64_t virtio_blk_features_inst(int32_t inst);
extern int32_t virtio_blk_read_inst(int32_t inst, uint64_t sector, uint8_t *buf, size_t len);
extern int32_t virtio_blk_write_inst(int32_t inst, uint64_t sector, const uint8_t *buf, size_t len);
extern int32_t virtio_blk_flush_inst(int32_t inst);
extern int32_t virtio_blk_read_vol_inst(int32_t inst, uint32_t vol, uint64_t sector, uint8_t *buf, size_t len);
extern int32_t virtio_blk_write_vol_inst(int32_t inst, uint32_t vol, uint64_t sector, const uint8_t *buf, size_t len);
extern int32_t virtio_blk_flush_vol_inst(int32_t inst, uint32_t vol);
extern uint8_t virtio_blk_last_status_inst(int32_t inst);
extern void virtio_blk_shutdown_inst(int32_t inst);
/* Batched synchronous block I/O: up to MAX_BATCH (8) requests per queue notify,
 * each up to virtio_blk_max_chunk() bytes (64 KiB, single data descriptor). */
extern size_t virtio_blk_max_chunk(void);
extern int32_t virtio_blk_read_batch_inst(int32_t inst, const uint64_t *sectors,
    uint8_t *const *bufs, const uint32_t *lens, size_t count);
extern int32_t virtio_blk_write_batch_inst(int32_t inst, const uint64_t *sectors,
    const uint8_t *const *bufs, const uint32_t *lens, size_t count);
extern int32_t virtio_blk_read_batch(const uint64_t *sectors,
    uint8_t *const *bufs, const uint32_t *lens, size_t count);
extern int32_t virtio_blk_write_batch(const uint64_t *sectors,
    const uint8_t *const *bufs, const uint32_t *lens, size_t count);
/* Async submit/poll (deep queue, up to 64 requests in flight) and Linux-style
 * SG/indirect requests + discard/write_zeroes (virtio-blk). */
extern int64_t virtio_blk_submit_async(int write, uint64_t sector, uint8_t *buf, size_t len);
extern int64_t virtio_blk_submit_async_inst(int32_t inst, int write, uint64_t sector, uint8_t *buf, size_t len);
extern uint64_t virtio_blk_poll_async_inst(int32_t inst, uint8_t *status);
extern uint64_t virtio_blk_wait_async_inst(int32_t inst, uint8_t *status);
extern int32_t virtio_blk_read_sg(uint64_t sector, const uint64_t *addrs, const uint32_t *lens, size_t nsegs);
extern int32_t virtio_blk_write_sg(uint64_t sector, const uint64_t *addrs, const uint32_t *lens, size_t nsegs);
extern int32_t virtio_blk_read_sg_inst(int32_t inst, uint64_t sector, const uint64_t *addrs, const uint32_t *lens, size_t nsegs);
extern int32_t virtio_blk_read_sg_vol_inst(int32_t inst, uint32_t vol, uint64_t sector, const uint64_t *addrs, const uint32_t *lens, size_t nsegs);
extern int32_t virtio_blk_write_sg_vol_inst(int32_t inst, uint32_t vol, uint64_t sector, const uint64_t *addrs, const uint32_t *lens, size_t nsegs);
extern int64_t virtio_blk_submit_sg_vol_async_inst(int32_t inst, int32_t write, uint32_t vol, uint64_t sector, const uint64_t *addrs, const uint32_t *lens, size_t nsegs);
extern uint64_t virtio_blk_poll_sg_vol_inst(int32_t inst, uint8_t *status);
extern int32_t virtio_blk_poll_sg_vol_batch_inst(int32_t inst, uint64_t *tokens, uint8_t *statuses, size_t max);
extern int32_t virtio_blk_write_sg_inst(int32_t inst, uint64_t sector, const uint64_t *addrs, const uint32_t *lens, size_t nsegs);
extern int32_t virtio_blk_discard(uint64_t sector, uint32_t len_bytes);
extern int32_t virtio_blk_write_zeroes(uint64_t sector, uint32_t len_bytes);
extern int32_t virtio_blk_discard_inst(int32_t inst, uint64_t sector, uint32_t len_bytes);
extern int32_t virtio_blk_write_zeroes_inst(int32_t inst, uint64_t sector, uint32_t len_bytes);

extern int32_t virtio_input_alloc_inst(void);
extern void virtio_input_free_inst(int32_t inst);
extern int32_t virtio_input_init_pci_inst(int32_t inst, const struct HalTable *hal, const struct BarMap *bars);
extern int32_t virtio_input_init_mmio_inst(int32_t inst, const struct HalTable *hal, size_t base);
extern uint64_t virtio_input_features_inst(int32_t inst);
extern int32_t virtio_input_name_inst(int32_t inst, uint8_t *out, size_t cap);
extern int32_t virtio_input_devids_inst(int32_t inst, void *out);
extern int32_t virtio_input_evbits_inst(int32_t inst, uint8_t ty, uint8_t *out);
extern int32_t virtio_input_absinfo_inst(int32_t inst, uint8_t axis, uint32_t *out);
extern int32_t virtio_input_read_inst(int32_t inst, uint8_t *out);
extern int32_t virtio_input_wait_inst(int32_t inst, uint8_t *out, uint32_t timeout_us);
extern void virtio_input_shutdown_inst(int32_t inst);
extern uint8_t virtio_input_ack_irq_inst(int32_t inst);
extern int32_t virtio_input_init_pci(const struct HalTable *hal, const struct BarMap *bars);
extern int32_t virtio_input_init(const struct HalTable *hal, size_t base);
extern uint64_t virtio_input_features(void);
extern int32_t virtio_input_name(uint8_t *out, size_t cap);
extern int32_t virtio_input_evbits(uint8_t ty, uint8_t *out);
extern int32_t virtio_input_absinfo(uint8_t axis, uint32_t *out);
extern int32_t virtio_input_read(uint8_t *out);
extern int32_t virtio_input_wait(uint8_t *out, uint32_t timeout_us);
extern uint8_t virtio_input_ack_irq(void);
extern void virtio_input_shutdown(void);

extern int32_t evio_channel_init_pci(const struct HalTable *hal, const struct BarMap *bars);
extern int32_t evio_channel_init(const struct HalTable *hal, size_t base);
extern uint64_t evio_channel_features(void);
extern int32_t evio_channel_state(void);
extern int32_t evio_channel_connect(uint32_t channel);
extern int32_t evio_channel_poll(void);
extern int32_t evio_channel_send(const uint8_t *data, size_t len);
extern int32_t evio_channel_recv(uint8_t *out, size_t cap);
extern int32_t evio_channel_last_frame(uint32_t *channel, uint16_t *op, uint32_t *len);
extern int32_t evio_channel_shutdown_stream(void);
extern void evio_channel_shutdown(void);

/* evio control plane (channel 0, ECP1): HELLO/CAPS + DISPLAY_SET/ACK + STATS. */
typedef int32_t (*evio_set_display_fn)(uint32_t width, uint32_t height);
typedef void (*evio_get_display_fn)(uint32_t *width, uint32_t *height);
extern int32_t evio_ctrl_init(evio_set_display_fn set_display, evio_get_display_fn get_display);
extern int32_t evio_ctrl_negotiated(void);
extern uint32_t evio_ctrl_caps(void);
extern uint32_t evio_ctrl_last_op(void);
typedef int32_t (*evio_volume_fn)(uint32_t volume, uint64_t sectors, uint8_t read_only, uint8_t add);
typedef int32_t (*evio_port_fn)(uint32_t port, const uint8_t *mac, uint8_t add);
extern void evio_ctrl_set_hotplug(evio_volume_fn volume, evio_port_fn port);

extern int32_t evio_shmem_init_pci(const struct HalTable *hal, const struct BarMap *bars);
extern int32_t evio_shmem_init(const struct HalTable *hal, size_t base);
extern uint64_t evio_shmem_features(void);
extern uint64_t evio_shmem_base(void);
extern uint64_t evio_shmem_size(void);
extern int32_t evio_shmem_notify(uint64_t offset, uint64_t len);
extern int32_t evio_shmem_notify_batch(const uint32_t *ops, const uint64_t *offsets,
    const uint64_t *lens, size_t count);
extern int32_t evio_shmem_sync(void);
extern void evio_shmem_shutdown(void);

/* ---- unified benchmark entry points (print `EVBENCH <dev> ...` via the HAL log) ---- */
extern int32_t virtio_blk_bench(const struct HalTable *hal, const struct BarMap *bars);
extern int32_t virtio_rng_bench(const struct HalTable *hal, const struct BarMap *bars);
extern int32_t virtio_net_bench(const struct HalTable *hal, const struct BarMap *bars);
extern int32_t virtio_gpu_bench(const struct HalTable *hal, const struct BarMap *bars);
extern int32_t virtio_snd_bench(const struct HalTable *hal, const struct BarMap *bars);
extern int32_t evio_shmem_win_init(uint8_t *buf, size_t len, uint32_t ring_entries,
    uint32_t max_chunk, int file_backed);
extern int32_t evio_shmem_win_produce_g2h(uint8_t *buf, size_t len, uint64_t off,
    uint32_t plen, uint32_t kind, uint32_t flags);
extern int32_t evio_shmem_win_consume_h2g(uint8_t *buf, size_t len, uint64_t *off,
    uint32_t *plen, uint32_t *kind, uint32_t *seq, int32_t *status);
extern int32_t evio_shmem_win_add_credit(uint8_t *buf, size_t len, int g2h, uint32_t delta);
/* Shared-memory reinforcement (branch feat/evio-shmem-dma): expose the mapped
 * evio-shmem window (guest VA `virt`, `len` bytes) as the virtio-core preferred
 * DMA region so virtqueue/request/data buffers are carved from the window
 * (already pinned as a host KVM memory slot) instead of per-OS contigmalloc.
 * The C ABI for the pool itself is virtio_dma_shared_register(virt, dma, len)
 * and virtio_dma_shared_unregister(). */
extern int32_t evio_shmem_use_as_dma(uint8_t *virt, size_t len);
extern int32_t virtio_dma_shared_register(uint8_t *virt, uint64_t dma, size_t len);
extern void virtio_dma_shared_unregister(void);

extern int32_t virtio_rpc_poll_evio(void);

extern int32_t virtio_gpu_init_pci(const struct HalTable *hal, const struct BarMap *bars);
extern int32_t virtio_gpu_init(const struct HalTable *hal, size_t base);
extern uint64_t virtio_gpu_features(void);
extern int32_t virtio_gpu_display_info(uint32_t *x, uint32_t *y, uint32_t *w, uint32_t *h);
extern int32_t virtio_gpu_framebuffer_init(uint32_t width, uint32_t height);
extern int32_t virtio_gpu_framebuffer_init_noscanout(uint32_t width, uint32_t height);
extern uint32_t virtio_gpu_width(void);
extern uint32_t virtio_gpu_height(void);
extern uint32_t virtio_gpu_stride(void);
extern uint8_t *virtio_gpu_framebuffer(void);
extern void virtio_gpu_clear(uint8_t b, uint8_t g, uint8_t r, uint8_t a);
extern void virtio_gpu_fill_rect(int32_t x, int32_t y, int32_t w, int32_t h, uint8_t b, uint8_t g, uint8_t r, uint8_t a);
extern int32_t virtio_gpu_flush(void);
extern int32_t virtio_gpu_flush_rect(uint32_t x, uint32_t y, uint32_t w, uint32_t h);
extern int32_t virtio_gpu_resize(uint32_t width, uint32_t height);
/* evio extensions: multi-display hot-plug (scanout 1..3) */
extern int32_t virtio_gpu_display_add(uint32_t scanout, uint32_t width, uint32_t height);
extern int32_t virtio_gpu_display_remove(uint32_t scanout);
extern int32_t virtio_gpu_display_flush(uint32_t scanout, uint32_t x, uint32_t y, uint32_t w, uint32_t h);
extern uint8_t *virtio_gpu_display_fb(uint32_t scanout, uint32_t *out_w, uint32_t *out_h, uint32_t *out_stride);
extern int32_t virtio_gpu_submit_raw(const uint8_t *cmd, size_t len, uint8_t notify);
extern int32_t virtio_gpu_flush_rect_async(uint32_t x, uint32_t y, uint32_t w, uint32_t h);
extern int32_t virtio_gpu_cmd_kick(void);
extern int32_t virtio_gpu_cmd_poll(uint8_t *out, size_t cap);
extern int32_t virtio_gpu_inflight(void);
extern void virtio_gpu_shutdown(void);

extern int32_t virtio_snd_alloc_inst(void);
extern void virtio_snd_free_inst(int32_t inst);
extern int32_t virtio_snd_init_pci_inst(int32_t inst, const struct HalTable *hal, const struct BarMap *bars);
extern int32_t virtio_snd_init_mmio_inst(int32_t inst, const struct HalTable *hal, size_t base);
extern uint64_t virtio_snd_features_inst(int32_t inst);
extern int32_t virtio_snd_counts_inst(int32_t inst, uint32_t *jacks, uint32_t *streams, uint32_t *chmaps, uint32_t *controls);
extern int32_t virtio_snd_pcm_info_inst(int32_t inst, uint32_t stream_id, uint8_t *direction, uint32_t *features, uint64_t *formats, uint64_t *rates, uint8_t *chmin, uint8_t *chmax);
extern int32_t virtio_snd_pcm_setup_inst(int32_t inst, uint32_t stream_id, uint32_t buffer_bytes, uint32_t period_bytes, uint8_t channels, uint8_t format, uint8_t rate);
extern int32_t virtio_snd_pcm_start_inst(int32_t inst, uint32_t stream_id, uint8_t start);
extern int32_t virtio_snd_pcm_release_inst(int32_t inst, uint32_t stream_id);
extern int32_t virtio_snd_pcm_write_inst(int32_t inst, uint32_t stream_id, const uint8_t *data, size_t len);
extern int32_t virtio_snd_play_silence_inst(int32_t inst, uint32_t stream_id, uint32_t frames);
extern int32_t virtio_snd_pcm_submit_inst(int32_t inst, uint32_t stream_id, const uint8_t *data, size_t len);
extern int32_t virtio_snd_pcm_enqueue_inst(int32_t inst, uint32_t stream_id, const uint8_t *data, size_t len);
extern int32_t virtio_snd_pcm_kick_inst(int32_t inst);
extern int32_t virtio_snd_poll_inst(int32_t inst);
extern int32_t virtio_snd_inflight_inst(int32_t inst);
extern void virtio_snd_shutdown_inst(int32_t inst);

/* ---- default MMIO accessors (x86 direct map) ---- */

static inline uint8_t ev_mmio_read8(void *ctx, size_t a)
{
	(void)ctx;
	return (*(volatile uint8_t *)a);
}

static inline void ev_mmio_write8(void *ctx, size_t a, uint8_t v)
{
	(void)ctx;
	*(volatile uint8_t *)a = v;
}

static inline uint16_t ev_mmio_read16(void *ctx, size_t a)
{
	(void)ctx;
	return (*(volatile uint16_t *)a);
}

static inline void ev_mmio_write16(void *ctx, size_t a, uint16_t v)
{
	(void)ctx;
	*(volatile uint16_t *)a = v;
}

static inline uint32_t ev_mmio_read32(void *ctx, size_t a)
{
	(void)ctx;
	return (*(volatile uint32_t *)a);
}

static inline void ev_mmio_write32(void *ctx, size_t a, uint32_t v)
{
	(void)ctx;
	*(volatile uint32_t *)a = v;
}

/* ---- raw bump DMA allocator over one pre-mapped contiguous region ----
 *
 * The shared Rust dma_pool (crates/virtio-core/src/dma_pool.rs) manages individual buffers
 * and recycling for every OS; the platform only provides raw contiguous chunks.  On the
 * platforms whose kernel API is a single pre-mapped region (illumos/NetBSD/OpenBSD/DragonFly)
 * this bump allocator hands out the whole chunks the Rust pool asks for.
 */
struct EvDmaBump {
	uint8_t *base;
	uint64_t pa;
	size_t off;
	size_t limit;
};

static inline int ev_dma_bump_alloc(struct EvDmaBump *b, size_t len, size_t align, struct DmaBuf *out)
{
	size_t at, a;

	if (len == 0 || b->base == NULL)
		return (0);
	if (align < 64)
		align = 64;
	a = (align + 63) & ~(size_t)63;
	at = (b->off + a - 1) & ~(a - 1);
	if (at + len > b->limit)
		return (0);
	b->off = at + len;
	for (size_t i = 0; i < len; i++)
		b->base[at + i] = 0;
	out->virt = b->base + at;
	out->dma = b->pa + at;
	out->len = len;
	return (1);
}

/* ---- shared path helper ---- */

static inline int ev_path(const uint8_t *p, size_t n, char *out, size_t cap)
{
	if (n == 0 || n >= cap)
		return (-22);
	for (size_t i = 0; i < n; i++)
		out[i] = (char)p[i];
	out[n] = 0;
	return (0);
}

/* ---- shared virtio-balloon self-test ---- */

struct EvBalloonTest {
	int32_t init_rc;
	uint64_t feats;
	uint32_t num_pages;
	uint32_t pfn;
	int32_t inf_rc;
	uint32_t actual_after_inf;
	int32_t def_rc;
	uint32_t actual_after_def;
	int config_ok;
	int pass;
};

static inline void ev_balloon_selftest(const struct HalTable *hal, const struct BarMap *bars,
    struct EvBalloonTest *r)
{
	struct DmaBuf page;
	uint32_t pfn;

	for (size_t i = 0; i < sizeof (*r); i++)
		((uint8_t *)r)[i] = 0;
	r->init_rc = virtio_balloon_init_pci(hal, bars);
	if (r->init_rc != 0) {
		r->pass = 0;
		return;
	}
	r->feats = virtio_balloon_features();
	r->num_pages = virtio_balloon_num_pages();
	if (!hal->dma_alloc(hal->ctx, 4096, 4096, &page)) {
		virtio_balloon_shutdown();
		r->pass = 0;
		return;
	}
	pfn = (uint32_t)(page.dma >> 12);
	r->pfn = pfn;
	r->inf_rc = virtio_balloon_inflate(&pfn, 1);
	r->actual_after_inf = virtio_balloon_actual();
	r->def_rc = virtio_balloon_deflate(&pfn, 1);
	r->actual_after_def = virtio_balloon_actual();
	r->config_ok = (virtio_balloon_config_actual() == r->actual_after_def);
	hal->dma_free(hal->ctx, &page);
	r->pass = (r->inf_rc == 1 && r->def_rc == 1 &&
	    r->actual_after_inf == 1 && r->actual_after_def == 0 && r->config_ok);
	virtio_balloon_shutdown();
}

/* ---- shared virtio-net self-test ---- */

struct EvioNetTest {
	int32_t init_rc;
	uint64_t feats;
	uint8_t mac[6];
	int32_t link_up;
	int32_t tx_rc;
	int32_t rx_rc;
	int mac_valid;
	int pass;
};

static inline void ev_net_selftest(const struct HalTable *hal, const struct BarMap *bars,
    struct EvioNetTest *r)
{
	uint8_t frame[60];
	uint8_t rxbuf[64];

	for (size_t i = 0; i < sizeof (*r); i++)
		((uint8_t *)r)[i] = 0;
	r->init_rc = virtio_net_init_pci_inst(0, hal, bars);
	if (r->init_rc != 0) {
		r->pass = 0;
		return;
	}
	r->feats = virtio_net_features_inst(0);
	virtio_net_mac_inst(0, r->mac);
	r->link_up = virtio_net_link_up_inst(0);
	r->mac_valid = 0;
	for (int i = 0; i < 6; i++)
		if (r->mac[i] != 0)
			r->mac_valid = 1;
	/* A 60-byte broadcast ARP request: valid Ethernet frame for the device to accept. */
	for (int i = 0; i < 60; i++)
		frame[i] = 0;
	for (int i = 0; i < 6; i++) {
		frame[i] = 0xff;
		frame[6 + i] = r->mac[i];
	}
	frame[12] = 0x08;
	frame[13] = 0x06;
	frame[14] = 0x00;
	frame[15] = 0x01;
	frame[16] = 0x08;
	frame[17] = 0x00;
	frame[18] = 0x06;
	frame[19] = 0x04;
	frame[20] = 0x00;
	frame[21] = 0x01;
	for (int i = 0; i < 6; i++)
		frame[22 + i] = r->mac[i];
	/* Sender IP 10.0.2.15, target 10.0.2.2 */
	frame[28] = 10; frame[29] = 0; frame[30] = 2; frame[31] = 15;
	frame[38] = 10; frame[39] = 0; frame[40] = 2; frame[41] = 2;
	r->tx_rc = virtio_net_tx_inst(0, frame, sizeof (frame));
	r->rx_rc = virtio_net_rx_inst(0, rxbuf, sizeof (rxbuf));
	r->pass = (r->tx_rc == (int32_t)sizeof (frame) && r->rx_rc >= 0 && r->mac_valid);
	virtio_net_shutdown_inst(0);
	(void)virtio_net_bench(hal, bars);
}

/* ---- shared virtio-blk self-test ---- */

struct EvioBlkTest {
	int32_t init_rc;
	uint64_t cap;
	uint32_t blksize;
	uint64_t feats;
	int32_t rn, wn, fl, rn2;
	int match;
	int pass;
	char data[25];
};

static inline void ev_blk_selftest(const struct HalTable *hal, const struct BarMap *bars,
    const char *msg, struct EvioBlkTest *r)
{
	uint8_t buf[512], cmp[512];
	size_t msglen = 0;

	while (msg[msglen] != 0 && msglen < 24)
		msglen++;
	for (int i = 0; i < 25; i++)
		r->data[i] = 0;
	r->init_rc = virtio_blk_init_pci(hal, bars);
	if (r->init_rc != 0) {
		r->pass = 0;
		return;
	}
	r->cap = virtio_blk_capacity();
	r->blksize = virtio_blk_block_size();
	r->feats = virtio_blk_features();
	for (int i = 0; i < 512; i++)
		buf[i] = 0;
	r->rn = virtio_blk_read(0, buf, 512);
	for (int i = 0; i < 512; i++)
		buf[i] = 0;
	for (size_t i = 0; i < msglen; i++)
		buf[i] = (uint8_t)msg[i];
	r->wn = virtio_blk_write(8, buf, 512);
	r->fl = virtio_blk_flush();
	for (int i = 0; i < 512; i++)
		cmp[i] = 0;
	r->rn2 = virtio_blk_read(8, cmp, 512);
	r->match = 1;
	for (size_t i = 0; i < msglen; i++) {
		if (cmp[i] != (uint8_t)msg[i]) {
			r->match = 0;
			break;
		}
	}
	for (int i = 0; i < 24; i++)
		r->data[i] = (char)cmp[i];
	r->pass = (r->rn == 512 && r->wn == 512 && r->fl == 0 && r->rn2 == 512 && r->match);
	virtio_blk_shutdown();
	(void)virtio_blk_bench(hal, bars);
}

/* ---- shared virtio-rng self-test ---- */

struct EvRngTest {
	int32_t init_rc;
	uint64_t feats;
	int32_t n1, n2;
	int nonzero;
	int differ;
	int pass;
	uint8_t data[8];
};

static inline void ev_rng_selftest(const struct HalTable *hal, const struct BarMap *bars,
    struct EvRngTest *r)
{
	uint8_t a[32], b[32];

	for (size_t i = 0; i < sizeof (*r); i++)
		((uint8_t *)r)[i] = 0;
	r->init_rc = virtio_rng_init_pci_inst(0, hal, bars);
	if (r->init_rc != 0) {
		r->pass = 0;
		return;
	}
	r->feats = virtio_rng_features_inst(0);
	for (int i = 0; i < 32; i++) {
		a[i] = 0;
		b[i] = 0;
	}
	r->n1 = virtio_rng_read_inst(0, a, sizeof (a));
	r->n2 = virtio_rng_read_inst(0, b, sizeof (b));
	r->nonzero = 0;
	for (int i = 0; i < 32; i++)
		if (a[i] != 0 || b[i] != 0)
			r->nonzero = 1;
	r->differ = 0;
	for (int i = 0; i < 32; i++)
		if (a[i] != b[i])
			r->differ = 1;
	for (int i = 0; i < 8; i++)
		r->data[i] = a[i];
	r->pass = (r->n1 == 32 && r->n2 == 32 && r->nonzero && r->differ);
	virtio_rng_shutdown_inst(0);
	(void)virtio_rng_bench(hal, bars);
}

/* ---- shared virtio-input self-test ---- */

struct EvInputTest {
	int32_t init_rc;
	uint64_t feats;
	char name[64];
	uint8_t ev_key[128];
	uint8_t has_key;
	int pass;
};

static inline void ev_input_selftest(const struct HalTable *hal, const struct BarMap *bars,
    struct EvInputTest *r)
{
	for (size_t i = 0; i < sizeof (*r); i++)
		((uint8_t *)r)[i] = 0;
	r->init_rc = virtio_input_init_pci(hal, bars);
	if (r->init_rc != 0) {
		r->pass = 0;
		return;
	}
	r->feats = virtio_input_features();
	virtio_input_name((uint8_t *)r->name, sizeof (r->name));
	/* EV_KEY = 1: query the bitmap and check that at least one key is advertised. */
	if (virtio_input_evbits(1, r->ev_key) == 0) {
		for (int i = 0; i < 128; i++) {
			if (r->ev_key[i] != 0) {
				r->has_key = 1;
				break;
			}
		}
	}
	r->pass = (r->name[0] != 0 && r->has_key);
	virtio_input_shutdown();
}

/* ---- shared virtio-gpu 2D self-test ---- */

struct EvioGpuTest {
	int32_t init_rc;
	uint64_t feats;
	int32_t disp_rc;
	uint32_t disp_w, disp_h;
	int32_t fb_rc;
	uint32_t width, height, stride;
	int32_t flush_rc;
	int pass;
};

static inline void ev_gpu_selftest(const struct HalTable *hal, const struct BarMap *bars,
    struct EvioGpuTest *r)
{
	uint32_t x = 0, y = 0;

	for (size_t i = 0; i < sizeof (*r); i++)
		((uint8_t *)r)[i] = 0;
	r->init_rc = virtio_gpu_init_pci(hal, bars);
	if (r->init_rc != 0) {
		r->pass = 0;
		return;
	}
	r->feats = virtio_gpu_features();
	r->disp_rc = virtio_gpu_display_info(&x, &y, &r->disp_w, &r->disp_h);
	/* Create a small 64x32 linear framebuffer (2D only, no 3D). */
	r->fb_rc = virtio_gpu_framebuffer_init(64, 32);
	if (r->fb_rc == 0) {
		r->width = virtio_gpu_width();
		r->height = virtio_gpu_height();
		r->stride = virtio_gpu_stride();
		virtio_gpu_clear(0x10, 0x20, 0x30, 0xff);
		virtio_gpu_fill_rect(8, 8, 16, 8, 0xff, 0x00, 0x00, 0xff);
		r->flush_rc = virtio_gpu_flush();
	}
	r->pass = (r->disp_rc == 0 && r->disp_w > 0 && r->disp_h > 0 &&
	    r->fb_rc == 0 && r->flush_rc == 0);
	virtio_gpu_shutdown();
	(void)virtio_gpu_bench(hal, bars);
}

/* ---- shared virtio-snd self-test ---- */

struct EvSndTest {
	int32_t init_rc;
	uint64_t feats;
	uint32_t jacks, streams, chmaps, controls;
	int32_t info_rc;
	uint8_t direction;
	uint32_t pcm_features;
	uint64_t formats, rates;
	uint8_t chmin, chmax;
	int32_t setup_rc;
	int32_t start_rc;
	int32_t play_rc;
	int32_t stop_rc;
	int32_t release_rc;
	int pass;
};

static inline void ev_snd_selftest(const struct HalTable *hal, const struct BarMap *bars,
    struct EvSndTest *r)
{
	uint32_t stream_id = 0;
	int found = 0;

	for (size_t i = 0; i < sizeof (*r); i++)
		((uint8_t *)r)[i] = 0;
	r->init_rc = virtio_snd_init_pci_inst(0, hal, bars);
	if (r->init_rc != 0) {
		r->pass = 0;
		return;
	}
	r->feats = virtio_snd_features_inst(0);
	virtio_snd_counts_inst(0, &r->jacks, &r->streams, &r->chmaps, &r->controls);
	for (uint32_t i = 0; i < r->streams && i < 8; i++) {
		uint8_t dir = 0;
		if (virtio_snd_pcm_info_inst(0, i, &dir, &r->pcm_features, &r->formats, &r->rates,
		    &r->chmin, &r->chmax) == 0 && dir == 0 /* OUTPUT */) {
			stream_id = i;
			r->info_rc = 0;
			r->direction = dir;
			found = 1;
			break;
		}
	}
	if (found) {
		r->setup_rc = virtio_snd_pcm_setup_inst(0, stream_id, 4096, 1024, 2, 5 /* S16 */, 7 /* 48000 */);
		if (r->setup_rc == 0) {
			r->start_rc = virtio_snd_pcm_start_inst(0, stream_id, 1);
			r->play_rc = virtio_snd_play_silence_inst(0, stream_id, 256);
			r->stop_rc = virtio_snd_pcm_start_inst(0, stream_id, 0);
			r->release_rc = virtio_snd_pcm_release_inst(0, stream_id);
		}
	}
	r->pass = (found && r->setup_rc == 0 && r->start_rc == 0 && r->play_rc == 0);
	virtio_snd_shutdown_inst(0);
	(void)virtio_snd_bench(hal, bars);
}

/* ---- shared evio-channel / evio-shmem self-test ---- */

struct EvEvioTest {
	int32_t ch_init_rc;
	uint64_t ch_feats;
	int32_t connect_rc;
	int32_t state;
	int32_t poll_rc;
	int32_t send_rc;
	int32_t recv_rc;
	int32_t shutdown_rc;
	int got_response;
	int ch_pass;
	int32_t shm_init_rc;
	uint64_t shm_base;
	uint64_t shm_size;
	int32_t shm_notify_rc;
	int shm_pass;
	char data[33];
};

static inline void ev_evio_selftest(const struct HalTable *hal, const struct BarMap *bars,
    struct EvEvioTest *r)
{
	uint8_t buf[64];
	uint32_t ch = 0;
	uint16_t op = 0;
	uint32_t len = 0;
	const char *msg = "evcore-evio-hello";

	for (size_t i = 0; i < sizeof (*r); i++)
		((uint8_t *)r)[i] = 0;
	r->ch_init_rc = evio_channel_init_pci(hal, bars);
	if (r->ch_init_rc == 0) {
		r->ch_feats = evio_channel_features();
		r->connect_rc = evio_channel_connect(1);
		if (r->connect_rc == 0) {
			for (int i = 0; i < 100; i++) {
				r->poll_rc += evio_channel_poll();
				r->state = evio_channel_state();
				if (r->state == 2)
					break;
				hal->delay_us(hal->ctx, 1000);
			}
			if (r->state == 2) {
				r->send_rc = evio_channel_send((const uint8_t *)msg, sizeof ("evcore-evio-hello") - 1);
				for (int i = 0; i < 100; i++) {
					int n = evio_channel_poll();
					r->poll_rc += n;
					if (n > 0)
						break;
					hal->delay_us(hal->ctx, 1000);
				}
				evio_channel_last_frame(&ch, &op, &len);
				r->recv_rc = evio_channel_recv(buf, sizeof (buf));
				if (r->recv_rc > 0) {
					for (int i = 0; i < 32; i++)
						r->data[i] = (char)buf[i];
					r->got_response = 1;
				}
				r->shutdown_rc = evio_channel_shutdown_stream();
			}
		}
		r->ch_pass = (r->connect_rc == 0 && r->state == 2 && r->send_rc == 17 &&
		    r->got_response && r->recv_rc > 0);
		evio_channel_shutdown();
	}
	r->shm_init_rc = evio_shmem_init_pci(hal, bars);
	if (r->shm_init_rc == 0) {
		r->shm_base = evio_shmem_base();
		r->shm_size = evio_shmem_size();
		r->shm_notify_rc = evio_shmem_notify(0, 64);
		r->shm_pass = (r->shm_base != 0 && r->shm_size >= 4096 && r->shm_notify_rc == 0);
		evio_shmem_shutdown();
	}
}

#endif /* EVCORE_ABI_H */
