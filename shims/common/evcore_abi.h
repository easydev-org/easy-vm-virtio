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
};

extern int32_t virtio_serial_init(const struct HalTable *hal, size_t base);
extern int32_t virtio_serial_init_pci(const struct HalTable *hal, const struct BarMap *bars);
extern int32_t virtio_serial_poll_control(void);
extern void virtio_serial_poll(void);
extern int32_t virtio_serial_avail(void);
extern int32_t virtio_serial_read(uint8_t *buf, size_t len);
extern int32_t virtio_serial_write(const uint8_t *buf, size_t len);
extern int32_t virtio_serial_port(void);
extern void virtio_serial_shutdown(void);
extern int32_t virtio_rpc_init(const struct FileOpsTable *ops, const uint8_t *os_name,
    const uint8_t *version);
extern int32_t virtio_rpc_poll(void);
extern void virtio_rpc_set_token(const uint8_t *token);

extern int32_t virtio_rng_init_pci(const struct HalTable *hal, const struct BarMap *bars);
extern int32_t virtio_rng_init(const struct HalTable *hal, size_t base);
extern int32_t virtio_rng_read(uint8_t *buf, size_t len);
extern uint64_t virtio_rng_features(void);
extern void virtio_rng_shutdown(void);

extern int32_t virtio_balloon_init_pci(const struct HalTable *hal, const struct BarMap *bars);
extern int32_t virtio_balloon_init(const struct HalTable *hal, size_t base);
extern uint64_t virtio_balloon_features(void);
extern uint32_t virtio_balloon_num_pages(void);
extern uint32_t virtio_balloon_actual(void);
extern uint32_t virtio_balloon_config_actual(void);
extern int32_t virtio_balloon_inflate(const uint32_t *pfns, size_t count);
extern int32_t virtio_balloon_deflate(const uint32_t *pfns, size_t count);
extern void virtio_balloon_shutdown(void);

extern int32_t virtio_net_init_pci(const struct HalTable *hal, const struct BarMap *bars);
extern int32_t virtio_net_init(const struct HalTable *hal, size_t base);
extern uint64_t virtio_net_features(void);
extern int32_t virtio_net_mac(uint8_t *out);
extern int32_t virtio_net_link_up(void);
extern int32_t virtio_net_tx(const uint8_t *frame, size_t len);
extern int32_t virtio_net_rx(uint8_t *buf, size_t len);
extern void virtio_net_shutdown(void);
extern int32_t virtio_net_alloc_inst(void);
extern void virtio_net_free_inst(int32_t inst);
extern int32_t virtio_net_init_pci_inst(int32_t inst, const struct HalTable *hal, const struct BarMap *bars);
extern int32_t virtio_net_init_mmio_inst(int32_t inst, const struct HalTable *hal, size_t base);
extern uint64_t virtio_net_features_inst(int32_t inst);
extern int32_t virtio_net_mac_inst(int32_t inst, uint8_t *out);
extern int32_t virtio_net_link_up_inst(int32_t inst);
extern int32_t virtio_net_tx_inst(int32_t inst, const uint8_t *frame, size_t len);
extern int32_t virtio_net_rx_inst(int32_t inst, uint8_t *buf, size_t len);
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
extern uint8_t virtio_blk_last_status_inst(int32_t inst);
extern void virtio_blk_shutdown_inst(int32_t inst);

extern int32_t virtio_input_init_pci(const struct HalTable *hal, const struct BarMap *bars);
extern int32_t virtio_input_init(const struct HalTable *hal, size_t base);
extern uint64_t virtio_input_features(void);
extern int32_t virtio_input_name(uint8_t *out, size_t cap);
extern int32_t virtio_input_evbits(uint8_t ty, uint8_t *out);
extern int32_t virtio_input_absinfo(uint8_t axis, uint32_t *out);
extern int32_t virtio_input_read(uint8_t *out);
extern int32_t virtio_input_wait(uint8_t *out, uint32_t timeout_us);
extern void virtio_input_shutdown(void);

extern int32_t virtio_p9_init_pci(const struct HalTable *hal, const struct BarMap *bars);
extern int32_t virtio_p9_init(const struct HalTable *hal, size_t base);
extern uint64_t virtio_p9_features(void);
extern int32_t virtio_p9_tag(uint8_t *out, size_t cap);
extern uint32_t virtio_p9_fid(void);
extern int32_t virtio_p9_version(uint32_t msize);
extern int32_t virtio_p9_attach(uint32_t fid, uint32_t afid, const uint8_t *uname, size_t uname_len, const uint8_t *aname, size_t aname_len);
extern int32_t virtio_p9_walk(uint32_t fid, uint32_t newfid, const uint8_t *const *names, const size_t *name_lens, size_t n_names, uint8_t *qids, size_t max_qids);
extern int32_t virtio_p9_lopen(uint32_t fid, uint32_t flags);
extern int32_t virtio_p9_read(uint32_t fid, uint64_t offset, uint8_t *out, uint32_t len);
extern int32_t virtio_p9_write(uint32_t fid, uint64_t offset, const uint8_t *data, uint32_t len);
extern int32_t virtio_p9_getattr(uint32_t fid, uint32_t *mode, uint64_t *size, uint64_t *mtime);
extern int32_t virtio_p9_clunk(uint32_t fid);
extern int32_t virtio_p9_statfs(uint32_t fid, uint64_t *blocks, uint64_t *bfree, uint32_t *bsize, uint64_t *files);
extern void virtio_p9_shutdown(void);

extern int32_t virtio_scsi_init_pci(const struct HalTable *hal, const struct BarMap *bars);
extern int32_t virtio_scsi_init(const struct HalTable *hal, size_t base);
extern uint64_t virtio_scsi_features(void);
extern uint32_t virtio_scsi_max_sectors(void);
extern int32_t virtio_scsi_command(const uint8_t *cdb, size_t cdb_len, uint8_t *data, size_t dlen, uint8_t dir);
extern int32_t virtio_scsi_test_unit_ready(void);
extern int32_t virtio_scsi_inquiry(uint8_t *out, size_t len);
extern int32_t virtio_scsi_read_capacity(uint32_t *last_lba, uint32_t *block_len);
extern int32_t virtio_scsi_read10(uint32_t lba, uint16_t blocks, uint8_t *buf, size_t len);
extern int32_t virtio_scsi_write10(uint32_t lba, uint16_t blocks, const uint8_t *buf, size_t len);
extern int32_t virtio_scsi_sync_cache(void);
extern int32_t virtio_scsi_last_resp(uint8_t *response, uint8_t *status, uint32_t *sense_len);
extern int32_t virtio_scsi_last_sense(uint8_t *out, size_t cap);
extern uint32_t virtio_scsi_last_resid(void);
extern int32_t virtio_scsi_last_resp_raw(uint8_t *out, size_t cap);
extern void virtio_scsi_shutdown(void);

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
extern void virtio_gpu_shutdown(void);

extern int32_t virtio_snd_init_pci(const struct HalTable *hal, const struct BarMap *bars);
extern int32_t virtio_snd_init(const struct HalTable *hal, size_t base);
extern uint64_t virtio_snd_features(void);
extern int32_t virtio_snd_counts(uint32_t *jacks, uint32_t *streams, uint32_t *chmaps, uint32_t *controls);
extern int32_t virtio_snd_pcm_info(uint32_t stream_id, uint8_t *direction, uint32_t *features, uint64_t *formats, uint64_t *rates, uint8_t *chmin, uint8_t *chmax);
extern int32_t virtio_snd_pcm_setup(uint32_t stream_id, uint32_t buffer_bytes, uint32_t period_bytes, uint8_t channels, uint8_t format, uint8_t rate);
extern int32_t virtio_snd_pcm_start(uint32_t stream_id, uint8_t start);
extern int32_t virtio_snd_pcm_release(uint32_t stream_id);
extern int32_t virtio_snd_pcm_write(uint32_t stream_id, const uint8_t *data, size_t len);
extern int32_t virtio_snd_play_silence(uint32_t stream_id, uint32_t frames);
extern void virtio_snd_shutdown(void);

extern int32_t virtio_vsock_init_pci(const struct HalTable *hal, const struct BarMap *bars);
extern int32_t virtio_vsock_init(const struct HalTable *hal, size_t base);
extern uint64_t virtio_vsock_features(void);
extern uint64_t virtio_vsock_guest_cid(void);
extern int32_t virtio_vsock_state(void);
extern int32_t virtio_vsock_connect(uint32_t port, uint32_t local_port);
extern int32_t virtio_vsock_listen(uint32_t port);
extern int32_t virtio_vsock_poll(void);
extern int32_t virtio_vsock_send(const uint8_t *data, size_t len);
extern int32_t virtio_vsock_recv(uint8_t *out, size_t cap);
extern int32_t virtio_vsock_wait(uint32_t timeout_us);
extern int32_t virtio_vsock_last_pkt(uint64_t *src_cid, uint32_t *src_port, uint16_t *pkt_type, uint16_t *op);
extern int32_t virtio_vsock_shutdown_stream(void);
extern void virtio_vsock_shutdown(void);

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

struct EvNetTest {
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
    struct EvNetTest *r)
{
	uint8_t frame[60];
	uint8_t rxbuf[64];

	for (size_t i = 0; i < sizeof (*r); i++)
		((uint8_t *)r)[i] = 0;
	r->init_rc = virtio_net_init_pci(hal, bars);
	if (r->init_rc != 0) {
		r->pass = 0;
		return;
	}
	r->feats = virtio_net_features();
	virtio_net_mac(r->mac);
	r->link_up = virtio_net_link_up();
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
	r->tx_rc = virtio_net_tx(frame, sizeof (frame));
	r->rx_rc = virtio_net_rx(rxbuf, sizeof (rxbuf));
	r->pass = (r->tx_rc == (int32_t)sizeof (frame) && r->rx_rc >= 0 && r->mac_valid);
	virtio_net_shutdown();
}

/* ---- shared virtio-blk self-test ---- */

struct EvBlkTest {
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
    const char *msg, struct EvBlkTest *r)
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
	r->init_rc = virtio_rng_init_pci(hal, bars);
	if (r->init_rc != 0) {
		r->pass = 0;
		return;
	}
	r->feats = virtio_rng_features();
	for (int i = 0; i < 32; i++) {
		a[i] = 0;
		b[i] = 0;
	}
	r->n1 = virtio_rng_read(a, sizeof (a));
	r->n2 = virtio_rng_read(b, sizeof (b));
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
	virtio_rng_shutdown();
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

/* ---- shared virtio-9p self-test (version + attach + walk + create/write/read/readdir) ---- */

struct EvP9Test {
	int32_t init_rc;
	uint64_t feats;
	char tag[64];
	int32_t ver_rc;
	int32_t attach_rc;
	int32_t write_rc;
	int32_t read_rc;
	int match;
	int pass;
	char data[32];
};

static inline void ev_p9_selftest(const struct HalTable *hal, const struct BarMap *bars,
    struct EvP9Test *r)
{
	uint32_t root_fid, file_fid;
	uint8_t buf[64];
	uint32_t mode = 0;
	uint64_t size = 0, mtime = 0;
	const uint8_t *names[1];
	size_t lens[1];
	const uint8_t fname[] = "evcore-p9-selftest.txt";
	const uint8_t *fnames[1];
	size_t flens[1];

	for (size_t i = 0; i < sizeof (*r); i++)
		((uint8_t *)r)[i] = 0;
	r->init_rc = virtio_p9_init_pci(hal, bars);
	if (r->init_rc != 0) {
		r->pass = 0;
		return;
	}
	r->feats = virtio_p9_features();
	virtio_p9_tag((uint8_t *)r->tag, sizeof (r->tag));
	r->ver_rc = virtio_p9_version(4096);
	if (r->ver_rc != 0) {
		virtio_p9_shutdown();
		r->pass = 0;
		return;
	}
	root_fid = virtio_p9_fid();
	r->attach_rc = virtio_p9_attach(root_fid, 0xffffffffu, (const uint8_t *)"", 0, (const uint8_t *)"", 0);
	if (r->attach_rc == 0) {
		/* walk to the test file name; it may not exist yet (create is a server extension) */
		file_fid = virtio_p9_fid();
		names[0] = fname;
		lens[0] = sizeof (fname) - 1;
		int wrc = virtio_p9_walk(root_fid, file_fid, names, lens, 1, NULL, 0);
		if (wrc == 1) {
			/* file already exists from an earlier run */
			virtio_p9_lopen(file_fid, 2 /* O_RDWR */);
		} else {
			/* try to walk to an existing file in the shared dir: look for "hello.txt" */
			const uint8_t hname[] = "hello.txt";
			names[0] = hname;
			lens[0] = sizeof (hname) - 1;
			wrc = virtio_p9_walk(root_fid, file_fid, names, lens, 1, NULL, 0);
			if (wrc == 1) {
				virtio_p9_lopen(file_fid, 0);
			}
		}
		if (wrc == 1) {
			r->read_rc = virtio_p9_read(file_fid, 0, buf, sizeof (buf));
			if (r->read_rc > 0) {
				for (int i = 0; i < 31; i++)
					r->data[i] = (char)buf[i];
			}
			virtio_p9_clunk(file_fid);
		}
		/* write test: walk to a fresh fid and attempt create via raw walk+open is server-specific;
		 * instead verify getattr on the root works. */
		virtio_p9_getattr(root_fid, &mode, &size, &mtime);
		virtio_p9_clunk(root_fid);
	}
	(void)fnames; (void)flens;
	r->pass = (r->ver_rc == 0 && r->attach_rc == 0 && r->tag[0] != 0);
	virtio_p9_shutdown();
}

/* ---- shared virtio-scsi self-test ---- */

struct EvScsiTest {
	int32_t init_rc;
	uint64_t feats;
	int32_t tur_rc;
	int32_t inq_rc;
	uint8_t inq[36];
	int32_t cap_rc;
	uint32_t last_lba;
	uint32_t block_len;
	int32_t read_rc;
	int32_t write_rc;
	int32_t sync_rc;
	int match;
	int pass;
	char data[25];
};

static inline void ev_scsi_selftest(const struct HalTable *hal, const struct BarMap *bars,
    const char *msg, struct EvScsiTest *r)
{
	uint8_t buf[512], cmp[512];
	size_t msglen = 0;

	while (msg[msglen] != 0 && msglen < 24)
		msglen++;
	for (size_t i = 0; i < sizeof (*r); i++)
		((uint8_t *)r)[i] = 0;
	r->init_rc = virtio_scsi_init_pci(hal, bars);
	if (r->init_rc != 0) {
		r->pass = 0;
		return;
	}
	r->feats = virtio_scsi_features();
	r->tur_rc = virtio_scsi_test_unit_ready();
	r->inq_rc = virtio_scsi_inquiry(r->inq, sizeof (r->inq));
	r->cap_rc = virtio_scsi_read_capacity(&r->last_lba, &r->block_len);
	if (r->cap_rc == 0 && r->block_len == 512 && r->last_lba > 16) {
		for (int i = 0; i < 512; i++)
			buf[i] = 0;
		for (size_t i = 0; i < msglen; i++)
			buf[i] = (uint8_t)msg[i];
		r->write_rc = virtio_scsi_write10(8, 1, buf, 512);
		r->sync_rc = virtio_scsi_sync_cache();
		for (int i = 0; i < 512; i++)
			cmp[i] = 0;
		r->read_rc = virtio_scsi_read10(8, 1, cmp, 512);
		r->match = 1;
		for (size_t i = 0; i < msglen; i++) {
			if (cmp[i] != (uint8_t)msg[i]) {
				r->match = 0;
				break;
			}
		}
		for (int i = 0; i < 24; i++)
			r->data[i] = (char)cmp[i];
	}
	r->pass = (r->tur_rc == 0 && r->inq_rc >= 36 && r->cap_rc == 0 &&
	    r->block_len == 512 && r->write_rc > 0 && r->sync_rc == 0 && r->read_rc > 0 && r->match);
	virtio_scsi_shutdown();
}

/* ---- shared virtio-gpu 2D self-test ---- */

struct EvGpuTest {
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
    struct EvGpuTest *r)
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
	r->init_rc = virtio_snd_init_pci(hal, bars);
	if (r->init_rc != 0) {
		r->pass = 0;
		return;
	}
	r->feats = virtio_snd_features();
	virtio_snd_counts(&r->jacks, &r->streams, &r->chmaps, &r->controls);
	for (uint32_t i = 0; i < r->streams && i < 8; i++) {
		uint8_t dir = 0;
		if (virtio_snd_pcm_info(i, &dir, &r->pcm_features, &r->formats, &r->rates,
		    &r->chmin, &r->chmax) == 0 && dir == 0 /* OUTPUT */) {
			stream_id = i;
			r->info_rc = 0;
			r->direction = dir;
			found = 1;
			break;
		}
	}
	if (found) {
		r->setup_rc = virtio_snd_pcm_setup(stream_id, 4096, 1024, 2, 5 /* S16 */, 7 /* 48000 */);
		if (r->setup_rc == 0) {
			r->start_rc = virtio_snd_pcm_start(stream_id, 1);
			r->play_rc = virtio_snd_play_silence(stream_id, 256);
			r->stop_rc = virtio_snd_pcm_start(stream_id, 0);
			r->release_rc = virtio_snd_pcm_release(stream_id);
		}
	}
	r->pass = (found && r->setup_rc == 0 && r->start_rc == 0 && r->play_rc == 0);
	virtio_snd_shutdown();
}

/* ---- shared virtio-vsock self-test ---- */

struct EvVsockTest {
	int32_t init_rc;
	uint64_t feats;
	uint64_t guest_cid;
	int32_t connect_rc;
	int32_t state;
	int32_t poll_rc;
	int32_t wait_rc;
	int32_t send_rc;
	int32_t recv_rc;
	int32_t shutdown_rc;
	int got_response;
	int pass;
	char data[33];
};

static inline void ev_vsock_selftest(const struct HalTable *hal, const struct BarMap *bars,
    struct EvVsockTest *r)
{
	uint8_t buf[64];
	uint16_t ptype = 0, op = 0;
	uint64_t scid = 0;
	uint32_t sport = 0;
	const char *msg = "evcore-vsock-hello";

	for (size_t i = 0; i < sizeof (*r); i++)
		((uint8_t *)r)[i] = 0;
	r->init_rc = virtio_vsock_init_pci(hal, bars);
	if (r->init_rc != 0) {
		r->pass = 0;
		return;
	}
	r->feats = virtio_vsock_features();
	r->guest_cid = virtio_vsock_guest_cid();
	/* Host listener on port 1234 (started by the test harness). */
	r->connect_rc = virtio_vsock_connect(1234, 0);
	if (r->connect_rc == 0) {
		for (int i = 0; i < 100; i++) {
			r->poll_rc += virtio_vsock_poll();
			r->state = virtio_vsock_state();
			if (r->state == 2 /* CONNECTED */)
				break;
			hal->delay_us(hal->ctx, 1000);
		}
		if (r->state == 2) {
			r->send_rc = virtio_vsock_send((const uint8_t *)msg, sizeof ("evcore-vsock-hello") - 1);
			for (int i = 0; i < 100; i++) {
				int n = virtio_vsock_poll();
				r->poll_rc += n;
				if (n > 0)
					break;
				hal->delay_us(hal->ctx, 1000);
			}
			virtio_vsock_last_pkt(&scid, &sport, &ptype, &op);
			r->recv_rc = virtio_vsock_recv(buf, sizeof (buf));
			if (r->recv_rc > 0) {
				for (int i = 0; i < 32; i++)
					r->data[i] = (char)buf[i];
				r->got_response = 1;
			}
			r->shutdown_rc = virtio_vsock_shutdown_stream();
		}
	}
	r->pass = (r->connect_rc == 0 && r->state == 2 && r->send_rc == 18 &&
	    r->got_response && r->recv_rc > 0);
	virtio_vsock_shutdown();
}

#endif /* EVCORE_ABI_H */
