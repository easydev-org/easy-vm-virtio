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

extern int32_t virtio_blk_init_pci(const struct HalTable *hal, const struct BarMap *bars);
extern uint64_t virtio_blk_capacity(void);
extern uint32_t virtio_blk_block_size(void);
extern uint64_t virtio_blk_features(void);
extern int32_t virtio_blk_read(uint64_t sector, uint8_t *buf, size_t len);
extern int32_t virtio_blk_write(uint64_t sector, const uint8_t *buf, size_t len);
extern int32_t virtio_blk_flush(void);
extern uint8_t virtio_blk_last_status(void);
extern void virtio_blk_shutdown(void);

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

/* ---- bump DMA allocator over one pre-mapped contiguous region ---- */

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

#endif /* EVCORE_ABI_H */
