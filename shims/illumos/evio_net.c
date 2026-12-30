/*
 * illumos GLD network driver shim for the portable Rust virtio core.
 *
 * Kept as a separate kernel module (its own major number) from `evcore`: a
 * GLD driver is a STREAMS driver (cb_str != NULL), and illumos' specfs
 * spec_size() reports size 0 for every block device on a STREAMS major.
 * Splitting the net driver into its own module lets `evcore` keep its block
 * device on a plain non-STREAMS major.
 *
 * Build: see Makefile. Load with add_drv -i '"pci1af4,1041"' evio_net.
 */
#include <sys/types.h>
#include <sys/conf.h>
#include <sys/modctl.h>
#include <sys/devops.h>
#include <sys/ddi.h>
#include <sys/sunddi.h>
#include <sys/kmem.h>
#include <sys/mutex.h>
#include <sys/taskq.h>
#include <sys/thread.h>
#include <sys/cmn_err.h>
#include <sys/debug.h>
#include <sys/errno.h>
#include <sys/stat.h>
#include <sys/pci.h>
#include <sys/ddidmareq.h>
#include <sys/ddi_impldefs.h>
#include <sys/sysmacros.h>
#include <sys/param.h>
#include <sys/gld.h>
#include <sys/dlpi.h>
#include <sys/ethernet.h>
#include <sys/mac.h>
#include <sys/stream.h>
#include <sys/strsun.h>
#include <sys/strsubr.h>
#include <sys/note.h>
#include <sys/kstat.h>
#include <sys/disp.h>

#include "evcore_abi.h"

#define EVIO_NET_MAX 4
#define EVIO_NET_BARS 6
#define EVIO_NET_DMA_SIZE (4 * 1024 * 1024)

struct evio_net_bar {
	ddi_acc_handle_t h;
	caddr_t va;
};

struct evio_net_state {
	dev_info_t *dip;
	int instance;
	ddi_acc_handle_t pci_h;
	struct evio_net_bar bars[EVIO_NET_BARS];
	ddi_dma_handle_t dma_h;
	ddi_acc_handle_t dma_acc;
	caddr_t dma_va;
	size_t dma_real;
	uint64_t dma_pa;
	struct EvDmaBump dma_bump;
	struct HalTable hal;
	int attached;

	int net_inst;
	gld_mac_info_t *net_mac;
	kmutex_t net_mtx;
	ddi_taskq_t *net_tq;
	uint8_t net_addr[ETHERADDRL];
	uint8_t net_bcast[ETHERADDRL];
	int net_started;
	int net_link_reported;
	uint64_t net_ipackets, net_opackets, net_ibytes, net_obytes;
	int net_stopped;
};

static struct evio_net_state evio_net_states[EVIO_NET_MAX];
static kmutex_t evio_net_attach_lock;
static int evio_net_ndev;

static int evio_net_gld_reset(gld_mac_info_t *);
static int evio_net_gld_start(gld_mac_info_t *);
static int evio_net_gld_stop(gld_mac_info_t *);
static int evio_net_gld_setmac(gld_mac_info_t *, unsigned char *);
static int evio_net_gld_send(gld_mac_info_t *, mblk_t *, uint32_t);
static int evio_net_gld_promisc(gld_mac_info_t *, int);
static int evio_net_gld_stats(gld_mac_info_t *, uint32_t *);
static int evio_net_gld_mcast(gld_mac_info_t *, uint32_t, const unsigned char *);
static void evio_net_poll(void *arg);

/* ---- HalTable glue ---- */

static uint32_t
en_pci_read_config(void *ctx, uint16_t off, uint8_t len)
{
	struct evio_net_state *st = ctx;
	ddi_acc_handle_t h = st->pci_h;

	switch (len) {
	case 1:
		return (pci_config_get8(h, off));
	case 2:
		return (pci_config_get16(h, off));
	default:
		return (pci_config_get32(h, off));
	}
}

static void
en_pci_write_config(void *ctx, uint16_t off, uint8_t len, uint32_t v)
{
	struct evio_net_state *st = ctx;
	ddi_acc_handle_t h = st->pci_h;

	switch (len) {
	case 1:
		pci_config_put8(h, off, (uint8_t)v);
		break;
	case 2:
		pci_config_put16(h, off, (uint16_t)v);
		break;
	default:
		pci_config_put32(h, off, v);
		break;
	}
}

static int
en_dma_alloc(void *ctx, size_t len, size_t align, struct DmaBuf *out)
{
	struct evio_net_state *st = ctx;

	return (ev_dma_bump_alloc(&st->dma_bump, len, align, out));
}

static void
en_dma_free(void *ctx, const struct DmaBuf *b)
{
	(void)ctx;
	(void)b;
}

static void
en_dma_sync(void *ctx, const struct DmaBuf *b, int fordev)
{
	struct evio_net_state *st = ctx;

	if (st->dma_h == NULL || b->virt == NULL)
		return;
	if (b->virt < st->dma_bump.base ||
	    b->virt >= st->dma_bump.base + st->dma_bump.limit)
		return;
	(void) ddi_dma_sync(st->dma_h,
	    (off_t)(b->virt - st->dma_bump.base), b->len,
	    fordev ? DDI_DMA_SYNC_FORDEV : DDI_DMA_SYNC_FORCPU);
}

static void
en_dma_sync_for_device(void *ctx, const struct DmaBuf *b)
{
	en_dma_sync(ctx, b, 1);
}

static void
en_dma_sync_for_cpu(void *ctx, const struct DmaBuf *b)
{
	en_dma_sync(ctx, b, 0);
}

static uint64_t
en_now_us(void *ctx)
{
	(void)ctx;
	return ((uint64_t)(gethrtime() / 1000));
}

static void
en_delay_us(void *ctx, uint32_t us)
{
	(void)ctx;
	if (us > 1000)
		delay(drv_usectohz(us));
	else
		drv_usecwait(us);
}

static size_t
en_page_size(void *ctx)
{
	(void)ctx;
	return (PAGESIZE);
}

static void
en_log(void *ctx, uint8_t level, const uint8_t *msg, size_t len)
{
	char buf[240];
	size_t n = len < sizeof (buf) - 1 ? len : sizeof (buf) - 1;

	(void)ctx;
	(void)level;
	bcopy(msg, buf, n);
	buf[n] = 0;
	cmn_err(CE_NOTE, "evio-net: %s", buf);
}

/* ---- BAR / DMA setup ---- */

static uint_t
en_bar_rnumber(dev_info_t *dip, uint_t bar)
{
	pci_regspec_t *regs;
	uint_t len, rcount;

	if (ddi_prop_lookup_int_array(DDI_DEV_T_ANY, dip, DDI_PROP_DONTPASS,
	    "reg", (int **)&regs, &len) != DDI_PROP_SUCCESS)
		return ((uint_t)-1);
	rcount = len * sizeof (int) / sizeof (pci_regspec_t);
	for (uint_t i = 0; i < rcount; i++) {
		if (PCI_REG_REG_G(regs[i].pci_phys_hi) ==
		    (PCI_CONF_BASE0 + sizeof (uint32_t) * bar)) {
			ddi_prop_free(regs);
			return (i);
		}
	}
	ddi_prop_free(regs);
	return ((uint_t)-1);
}

static int
en_map_bars(struct evio_net_state *st)
{
	dev_info_t *dip = st->dip;
	ddi_device_acc_attr_t attr = {
		.devacc_attr_version = DDI_DEVICE_ATTR_V1,
		.devacc_attr_endian_flags = DDI_NEVERSWAP_ACC,
		.devacc_attr_dataorder = DDI_STORECACHING_OK_ACC,
		.devacc_attr_access = DDI_DEFAULT_ACC
	};
	int i;

	for (i = 0; i < EVIO_NET_BARS; i++) {
		uint32_t v;
		uint_t rn;
		caddr_t va;
		ddi_acc_handle_t h;

		v = pci_config_get32(st->pci_h, PCI_CONF_BASE0 + i * 4);
		if ((v & 1) != 0)
			continue;
		if (v == 0 || v == 0xffffffff)
			continue;
		rn = en_bar_rnumber(dip, i);
		if (rn == (uint_t)-1) {
			dev_err(dip, CE_WARN, "no reg property for BAR%d", i);
			return (DDI_FAILURE);
		}
		if (ddi_regs_map_setup(dip, rn, &va, 0, 0, &attr, &h) != DDI_SUCCESS) {
			dev_err(dip, CE_WARN, "ddi_regs_map_setup BAR%d failed", i);
			return (DDI_FAILURE);
		}
		st->bars[i].h = h;
		st->bars[i].va = va;
		if (((v >> 1) & 3) == 2 && i + 1 < EVIO_NET_BARS) {
			st->bars[i + 1].va = va;
			i++;
		}
	}
	return (DDI_SUCCESS);
}

static void
en_unmap_bars(struct evio_net_state *st)
{
	int i;

	for (i = 0; i < EVIO_NET_BARS; i++) {
		if (st->bars[i].h != NULL) {
			ddi_regs_map_free(&st->bars[i].h);
			st->bars[i].h = NULL;
			st->bars[i].va = NULL;
		}
	}
}

static int
en_alloc_dma(struct evio_net_state *st)
{
	dev_info_t *dip = st->dip;
	ddi_dma_attr_t attr = {
		.dma_attr_version = DMA_ATTR_V0,
		.dma_attr_addr_lo = 0,
		.dma_attr_addr_hi = 0xFFFFFFFFFFFFFFFFULL,
		.dma_attr_count_max = EVIO_NET_DMA_SIZE,
		.dma_attr_align = 1,
		.dma_attr_burstsizes = 1,
		.dma_attr_minxfer = 1,
		.dma_attr_maxxfer = EVIO_NET_DMA_SIZE,
		.dma_attr_seg = 0xFFFFFFFFFFFFFFFFULL,
		.dma_attr_sgllen = 1,
		.dma_attr_granular = 1,
		.dma_attr_flags = 0
	};
	ddi_device_acc_attr_t acc = {
		.devacc_attr_version = DDI_DEVICE_ATTR_V1,
		.devacc_attr_endian_flags = DDI_NEVERSWAP_ACC,
		.devacc_attr_dataorder = DDI_STORECACHING_OK_ACC,
		.devacc_attr_access = DDI_DEFAULT_ACC
	};
	ddi_dma_cookie_t cookie;
	uint_t ncookie;
	int r;

	if (ddi_dma_alloc_handle(dip, &attr, DDI_DMA_SLEEP, NULL,
	    &st->dma_h) != DDI_SUCCESS) {
		dev_err(dip, CE_WARN, "ddi_dma_alloc_handle failed");
		return (DDI_FAILURE);
	}
	r = ddi_dma_mem_alloc(st->dma_h, EVIO_NET_DMA_SIZE, &acc,
	    DDI_DMA_CONSISTENT | DDI_DMA_STREAMING, DDI_DMA_SLEEP, NULL,
	    &st->dma_va, &st->dma_real, &st->dma_acc);
	if (r != DDI_SUCCESS) {
		dev_err(dip, CE_WARN, "ddi_dma_mem_alloc failed %d", r);
		return (DDI_FAILURE);
	}
	bzero(st->dma_va, st->dma_real);
	r = ddi_dma_addr_bind_handle(st->dma_h, NULL, st->dma_va,
	    st->dma_real, DDI_DMA_RDWR | DDI_DMA_CONSISTENT, DDI_DMA_SLEEP,
	    NULL, &cookie, &ncookie);
	if (r != DDI_DMA_MAPPED) {
		dev_err(dip, CE_WARN, "ddi_dma_addr_bind_handle failed %d", r);
		return (DDI_FAILURE);
	}
	st->dma_bump.base = (uint8_t *)st->dma_va;
	st->dma_bump.pa = (uint64_t)cookie.dmac_laddress;
	st->dma_bump.off = 0;
	st->dma_bump.limit = EVIO_NET_DMA_SIZE;
	return (DDI_SUCCESS);
}

static void
en_free_dma(struct evio_net_state *st)
{
	if (st->dma_h != NULL) {
		(void) ddi_dma_unbind_handle(st->dma_h);
		if (st->dma_va != NULL)
			ddi_dma_mem_free(&st->dma_acc);
		ddi_dma_free_handle(&st->dma_h);
		st->dma_h = NULL;
		st->dma_va = NULL;
	}
	st->dma_bump.base = NULL;
	st->dma_bump.limit = 0;
}

/* ---- GLD callbacks ---- */

static int
evio_net_gld_reset(gld_mac_info_t *macp)
{
	(void)macp;
	return (GLD_SUCCESS);
}

static int
evio_net_gld_start(gld_mac_info_t *macp)
{
	struct evio_net_state *st = (struct evio_net_state *)macp->gldm_private;

	if (st == NULL)
		return (GLD_FAILURE);
	/*
	 * gldm_start() is called with GLD's per-MAC rwlock held; calling
	 * gld_linkstate() here would recursively rw_enter that lock and
	 * panic.  Report the link state from the RX taskq instead.
	 */
	st->net_started = 1;
	st->net_link_reported = 0;
	if (st->net_tq == NULL) {
		st->net_stopped = 0;
		st->net_tq = ddi_taskq_create(st->dip, "evio-net", 1,
		    TASKQ_DEFAULTPRI, 0);
		if (st->net_tq != NULL)
			(void) ddi_taskq_dispatch(st->net_tq, evio_net_poll, st,
			    TQ_SLEEP);
	}
	return (GLD_SUCCESS);
}

static int
evio_net_gld_stop(gld_mac_info_t *macp)
{
	struct evio_net_state *st = (struct evio_net_state *)macp->gldm_private;

	if (st != NULL)
		st->net_started = 0;
	return (GLD_SUCCESS);
}

static int
evio_net_gld_setmac(gld_mac_info_t *macp, unsigned char *ep)
{
	(void)macp;
	(void)ep;
	return (GLD_SUCCESS);
}

static int
evio_net_gld_send(gld_mac_info_t *macp, mblk_t *mp, uint32_t vtag)
{
	struct evio_net_state *st = (struct evio_net_state *)macp->gldm_private;
	uint8_t frame[2048];
	size_t len = 0;
	mblk_t *bp;
	int rc;

	(void)vtag;
	if (st == NULL || st->net_inst < 0)
		return (GLD_FAILURE);
	for (bp = mp; bp != NULL && len < sizeof (frame); bp = bp->b_cont) {
		size_t n = MIN((size_t)MBLKL(bp), sizeof (frame) - len);
		bcopy(bp->b_rptr, frame + len, n);
		len += n;
	}
	if (len < 14 || len > sizeof (frame))
		return (GLD_FAILURE);
	mutex_enter(&st->net_mtx);
	rc = virtio_net_tx_inst(st->net_inst, frame, len);
	mutex_exit(&st->net_mtx);
	if (rc < 0)
		return (GLD_FAILURE);
	st->net_opackets++;
	st->net_obytes += len;
	return (GLD_SUCCESS);
}

static int
evio_net_gld_promisc(gld_mac_info_t *macp, int flags)
{
	(void)macp;
	(void)flags;
	return (GLD_SUCCESS);
}

static int
evio_net_gld_stats(gld_mac_info_t *macp, uint32_t *stats)
{
	/* GLD passes struct gld_stats * (not uint32_t *); update the counters. */
	struct gld_stats *gs = (struct gld_stats *)stats;
	struct evio_net_state *st = (struct evio_net_state *)macp->gldm_private;

	if (st == NULL)
		return (GLD_FAILURE);
	gs->glds_pktxmt64 = st->net_opackets;
	gs->glds_pktrcv64 = st->net_ipackets;
	gs->glds_bytexmt64 = st->net_obytes;
	gs->glds_bytercv64 = st->net_ibytes;
	gs->glds_speed = 10000000000ULL;
	gs->glds_duplex = GLD_DUPLEX_FULL;
	gs->glds_media = GLDM_TP;
	return (GLD_SUCCESS);
}

static int
evio_net_gld_mcast(gld_mac_info_t *macp, uint32_t flag, const unsigned char *ep)
{
	(void)macp;
	(void)flag;
	(void)ep;
	return (GLD_SUCCESS);
}

static void
evio_net_poll(void *arg)
{
	struct evio_net_state *st = arg;
	uint8_t *buf;

	buf = kmem_alloc(2048, KM_SLEEP);
	while (!st->net_stopped) {
		int n;

		if (st->net_inst >= 0 && st->net_started) {
			if (!st->net_link_reported) {
				st->net_link_reported = 1;
				if (virtio_net_link_up_inst(st->net_inst))
					gld_linkstate(st->net_mac,
					    GLD_LINKSTATE_UP);
				else
					gld_linkstate(st->net_mac,
					    GLD_LINKSTATE_DOWN);
			}
			for (;;) {
				mblk_t *mp;

				mutex_enter(&st->net_mtx);
				n = virtio_net_rx_inst(st->net_inst, buf, 2048);
				mutex_exit(&st->net_mtx);
				if (n <= 0)
					break;
				mp = allocb(n, BPRI_MED);
				if (mp == NULL)
					continue;
				bcopy(buf, mp->b_wptr, n);
				mp->b_wptr += n;
				st->net_ipackets++;
				st->net_ibytes += n;
				gld_recv(st->net_mac, mp);
			}
		}
		delay(drv_usectohz(1000));
	}
	kmem_free(buf, 2048);
}

/* ---- STREAMS / GLD driver registration ---- */

static struct module_info evio_net_minfo = {
	0,		/* mi_idnum */
	"evio-net",	/* mi_idname */
	0,		/* mi_minpsz */
	32768,		/* mi_maxpsz */
	64 * 1024,	/* mi_hiwat */
	0,		/* mi_lowat */
};

static struct qinit evio_net_rinit = {
	NULL,		/* qi_putp */
	gld_rsrv,	/* qi_srvp */
	gld_open,	/* qi_qopen */
	gld_close,	/* qi_qclose */
	NULL,		/* qi_qadmin */
	&evio_net_minfo,	/* qi_minfo */
	NULL		/* qi_mstat */
};

static struct qinit evio_net_winit = {
	gld_wput,	/* qi_putp */
	gld_wsrv,	/* qi_srvp */
	NULL,		/* qi_qopen */
	NULL,		/* qi_qclose */
	NULL,		/* qi_qadmin */
	&evio_net_minfo,	/* qi_minfo */
	NULL		/* qi_mstat */
};

static struct streamtab evio_net_streamtab = {
	&evio_net_rinit,	/* st_rdinit */
	&evio_net_winit,	/* st_wrinit */
	NULL,		/* st_muxrinit */
	NULL		/* st_muxwrinit */
};

static struct cb_ops evio_net_cb_ops = {
	.cb_open = nulldev,
	.cb_close = nulldev,
	.cb_strategy = nodev,
	.cb_print = nodev,
	.cb_dump = nodev,
	.cb_read = nodev,
	.cb_write = nodev,
	.cb_ioctl = nodev,
	.cb_devmap = nodev,
	.cb_mmap = nodev,
	.cb_segmap = nodev,
	.cb_chpoll = nochpoll,
	.cb_prop_op = ddi_prop_op,
	.cb_str = &evio_net_streamtab,
	.cb_flag = D_MP,
	.cb_rev = CB_REV,
	.cb_aread = nodev,
	.cb_awrite = nodev,
};

static int
evio_net_attach(dev_info_t *dip, ddi_attach_cmd_t cmd)
{
	struct evio_net_state *st;
	struct BarMap bars;
	uint16_t vid, did;
	uint8_t mac[ETHERADDRL];
	int inst, rc, i, nst;

	if (cmd != DDI_ATTACH)
		return (DDI_FAILURE);
	inst = ddi_get_instance(dip);
	if (inst < 0 || inst >= EVIO_NET_MAX)
		return (DDI_FAILURE);
	st = &evio_net_states[inst];
	mutex_enter(&evio_net_attach_lock);
	if (st->attached) {
		mutex_exit(&evio_net_attach_lock);
		return (DDI_SUCCESS);
	}
	st->dip = dip;
	st->instance = inst;
	st->net_inst = -1;

	if (pci_config_setup(dip, &st->pci_h) != DDI_SUCCESS) {
		dev_err(dip, CE_WARN, "pci_config_setup failed");
		mutex_exit(&evio_net_attach_lock);
		return (DDI_FAILURE);
	}
	vid = pci_config_get16(st->pci_h, PCI_CONF_VENID);
	did = pci_config_get16(st->pci_h, PCI_CONF_DEVID);
	dev_err(dip, CE_NOTE, "vendor=%x device=%x", vid, did);
	if (vid != 0x1af4 || (did != 0x1041 && did != 0x1000)) {
		pci_config_teardown(&st->pci_h);
		mutex_exit(&evio_net_attach_lock);
		return (DDI_FAILURE);
	}
	if (en_map_bars(st) != DDI_SUCCESS)
		goto fail;
	if (en_alloc_dma(st) != DDI_SUCCESS)
		goto fail;

	bzero(&st->hal, sizeof (st->hal));
	st->hal.ctx = st;
	st->hal.mmio_read8 = ev_mmio_read8;
	st->hal.mmio_write8 = ev_mmio_write8;
	st->hal.mmio_read16 = ev_mmio_read16;
	st->hal.mmio_write16 = ev_mmio_write16;
	st->hal.mmio_read32 = ev_mmio_read32;
	st->hal.mmio_write32 = ev_mmio_write32;
	st->hal.pci_read_config = en_pci_read_config;
	st->hal.pci_write_config = en_pci_write_config;
	st->hal.dma_alloc = en_dma_alloc;
	st->hal.dma_free = en_dma_free;
	st->hal.dma_sync_for_device = en_dma_sync_for_device;
	st->hal.dma_sync_for_cpu = en_dma_sync_for_cpu;
	st->hal.now_us = en_now_us;
	st->hal.delay_us = en_delay_us;
	st->hal.page_size = en_page_size;
	st->hal.log = en_log;

	bzero(&bars, sizeof (bars));
	for (i = 0; i < EVIO_NET_BARS; i++)
		bars.bases[i] = (size_t)st->bars[i].va;

	nst = virtio_net_alloc_inst();
	if (nst < 0)
		goto fail;
	st->net_inst = nst;
	rc = virtio_net_init_pci_inst(nst, &st->hal, &bars);
	if (rc != 0) {
		dev_err(dip, CE_WARN, "virtio_net_init_pci_inst failed rc=%d", rc);
		virtio_net_free_inst(nst);
		st->net_inst = -1;
		goto fail;
	}
	if (virtio_net_mac_inst(nst, mac) != 0 ||
	    (mac[0] == 0 && mac[1] == 0 && mac[2] == 0 &&
	     mac[3] == 0 && mac[4] == 0 && mac[5] == 0)) {
		mac[0] = 0x52; mac[1] = 0x54; mac[2] = 0x00;
		mac[3] = 0x12; mac[4] = 0x34; mac[5] = (uint8_t)(0x40 + nst);
	}
	mutex_init(&st->net_mtx, NULL, MUTEX_DRIVER, NULL);
	memcpy(st->net_addr, mac, ETHERADDRL);
	memset(st->net_bcast, 0xff, ETHERADDRL);

	{
		gld_mac_info_t *macp;

		macp = gld_mac_alloc(dip);
		if (macp == NULL) {
			virtio_net_shutdown_inst(nst);
			st->net_inst = -1;
			goto fail;
		}
		macp->gldm_devinfo = dip;
		macp->gldm_private = (caddr_t)st;
		macp->gldm_vendor_addr = st->net_addr;
		macp->gldm_broadcast_addr = st->net_bcast;
		macp->gldm_ident = "evio-net";
		macp->gldm_type = DL_ETHER;
		macp->gldm_minpkt = 0;
		macp->gldm_maxpkt = ETHERMTU;
		macp->gldm_addrlen = ETHERADDRL;
		macp->gldm_saplen = -2;
		macp->gldm_ppa = inst;
		macp->gldm_capabilities = GLD_CAP_LINKSTATE;
		macp->gldm_reset = evio_net_gld_reset;
		macp->gldm_start = evio_net_gld_start;
		macp->gldm_stop = evio_net_gld_stop;
		macp->gldm_set_mac_addr = evio_net_gld_setmac;
		macp->gldm_send = (int (*)())evio_net_gld_send;
		macp->gldm_set_promiscuous = evio_net_gld_promisc;
		macp->gldm_get_stats = (int (*)())evio_net_gld_stats;
		macp->gldm_ioctl = NULL;
		macp->gldm_set_multicast = (int (*)())evio_net_gld_mcast;
		macp->gldm_intr = NULL;
		macp->gldm_mctl = NULL;
		st->net_mac = macp;
		rc = gld_register(dip, (char *)ddi_driver_name(dip), macp);
		if (rc != DDI_SUCCESS) {
			dev_err(dip, CE_WARN, "gld_register failed %d", rc);
			gld_mac_free(macp);
			st->net_mac = NULL;
			virtio_net_shutdown_inst(nst);
			st->net_inst = -1;
			goto fail;
		}
	}
	st->net_stopped = 0;
	st->attached = 1;
	evio_net_ndev++;
	ddi_report_dev(dip);
	dev_err(dip, CE_NOTE, "virtio-net evio-net%d mac=%02x:%02x:%02x:%02x:%02x:%02x inst=%d",
	    inst, mac[0], mac[1], mac[2], mac[3], mac[4], mac[5], st->net_inst);
	mutex_exit(&evio_net_attach_lock);
	return (DDI_SUCCESS);

fail:
	en_unmap_bars(st);
	en_free_dma(st);
	if (st->pci_h != NULL) {
		pci_config_teardown(&st->pci_h);
		st->pci_h = NULL;
	}
	mutex_exit(&evio_net_attach_lock);
	return (DDI_FAILURE);
}

static int
evio_net_detach(dev_info_t *dip, ddi_detach_cmd_t cmd)
{
	struct evio_net_state *st;
	int inst;

	if (cmd != DDI_DETACH)
		return (DDI_FAILURE);
	inst = ddi_get_instance(dip);
	if (inst < 0 || inst >= EVIO_NET_MAX)
		return (DDI_FAILURE);
	st = &evio_net_states[inst];
	mutex_enter(&evio_net_attach_lock);
	if (!st->attached) {
		mutex_exit(&evio_net_attach_lock);
		return (DDI_SUCCESS);
	}
	st->net_stopped = 1;
	st->net_started = 0;
	if (st->net_tq != NULL) {
		ddi_taskq_wait(st->net_tq);
		ddi_taskq_destroy(st->net_tq);
		st->net_tq = NULL;
	}
	if (st->net_mac != NULL) {
		(void) gld_unregister(st->net_mac);
		gld_mac_free(st->net_mac);
		st->net_mac = NULL;
	}
	if (st->net_inst >= 0) {
		virtio_net_shutdown_inst(st->net_inst);
		st->net_inst = -1;
	}
	en_unmap_bars(st);
	en_free_dma(st);
	if (st->pci_h != NULL) {
		pci_config_teardown(&st->pci_h);
		st->pci_h = NULL;
	}
	st->attached = 0;
	evio_net_ndev--;
	mutex_exit(&evio_net_attach_lock);
	return (DDI_SUCCESS);
}

static struct dev_ops evio_net_ops_dev = {
	.devo_rev = DEVO_REV,
	.devo_refcnt = 0,
	.devo_getinfo = gld_getinfo,
	.devo_identify = nulldev,
	.devo_probe = nulldev,
	.devo_attach = evio_net_attach,
	.devo_detach = evio_net_detach,
	.devo_reset = nodev,
	.devo_cb_ops = &evio_net_cb_ops,
	.devo_bus_ops = NULL,
	.devo_power = NULL,
	.devo_quiesce = ddi_quiesce_not_supported,
};

static struct modldrv evio_net_modldrv = {
	.drv_modops = &mod_driverops,
	.drv_linkinfo = "Easy Hypervisor virtio-net",
	.drv_dev_ops = &evio_net_ops_dev,
};

static struct modlinkage evio_net_modlinkage = {
	.ml_rev = MODREV_1,
	.ml_linkage = { &evio_net_modldrv, NULL },
};

int
_init(void)
{
	int err;

	mutex_init(&evio_net_attach_lock, NULL, MUTEX_DRIVER, NULL);
	err = mod_install(&evio_net_modlinkage);
	if (err != 0)
		mutex_destroy(&evio_net_attach_lock);
	return (err);
}

int
_fini(void)
{
	int err;

	if (evio_net_ndev > 0)
		return (EBUSY);
	err = mod_remove(&evio_net_modlinkage);
	if (err == 0)
		mutex_destroy(&evio_net_attach_lock);
	return (err);
}

int
_info(struct modinfo *modinfop)
{
	return (mod_info(&evio_net_modlinkage, modinfop));
}
