/*
 * illumos kernel shim for the portable Rust virtio core (virtio-core, no_std staticlib).
 *
 * A loadable Solaris 11.4 driver (`evcore`) that implements the C `HalTable` using illumos DDI:
 *   - PCI config space via pci_config_setup() and pci_config_get/put accessors
 *   - BAR mapping via ddi_regs_map_setup() on the device reg properties
 *   - DMA buffers via ddi_dma_alloc_handle() + ddi_dma_mem_alloc() + ddi_dma_addr_bind_handle()
 *   - time via gethrtime() and drv_usecwait()
 * and drives a virtio-serial PCI function (QEMU virtio-serial-pci-non-transitional,
 * 1af4:1043) with the Rust core, serving the private EVRP RPC protocol over the named port
 * using kernel VFS calls (vn_openat/vn_rdwr/VN_RELE/fop_getattr/fop_readdir).
 *
 * Build: see Makefile. Load with add_drv -i '"pci1af4,1043"' evcore.
 *
 * Differences from the illumos shim: Solaris 11.4 krtld rejects R_AMD64_PLT32 relocations
 * (build-rust.sh + patch-reloc.py rewrites them to PC32), does not export dev_err() (use
 * cmn_err), and lacks VN_RELE as an exported symbol (inline vrele()/vput() are used via
 * the kernel headers).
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
#include <sys/vnode.h>
#include <sys/debug.h>
#include <sys/errno.h>
#include <sys/file.h>
#include <sys/vnode.h>
#include <sys/pathname.h>
#include <sys/uio.h>
#include <sys/dirent.h>
#include <sys/stat.h>
#include <sys/pci.h>
#include <sys/ddidmareq.h>
#include <sys/ddi_impldefs.h>
#include <sys/ddidevmap.h>
#include <sys/sysmacros.h>
#include <sys/param.h>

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

extern int32_t virtio_blk_init_pci(const struct HalTable *hal, const struct BarMap *bars);
extern uint64_t virtio_blk_capacity(void);
extern uint32_t virtio_blk_block_size(void);
extern uint64_t virtio_blk_features(void);
extern int32_t virtio_blk_read(uint64_t sector, uint8_t *buf, size_t len);
extern int32_t virtio_blk_write(uint64_t sector, const uint8_t *buf, size_t len);
extern int32_t virtio_blk_flush(void);
extern uint8_t virtio_blk_last_status(void);
extern void virtio_blk_shutdown(void);

/* ---- per-instance state (normally one device; use an array) ---- */

#define EVCORE_MAX 4
#define EVCORE_BARS 6

struct evcore_bar {
	ddi_acc_handle_t h;
	caddr_t va;
};

struct evcore_state {
	dev_info_t *dip;
	int instance;
	ddi_acc_handle_t pci_h;
	struct evcore_bar bars[EVCORE_BARS];
	ddi_dma_handle_t dma_h;
	ddi_acc_handle_t dma_acc;
	caddr_t dma_va;
	size_t dma_real;
	uint64_t dma_pa;
	int attached;
	int stopped;
	int port;
	ddi_taskq_t *tq;
	kmutex_t lock;
	kcondvar_t cv;
	struct HalTable hal;
};

static struct evcore_state evcore_states[EVCORE_MAX];
static int evcore_ndev;
/* Serialises attach()/detach(): devfsadm and add_drv can probe/attach concurrently. */
static kmutex_t evcore_attach_lock;

static struct evcore_state *
ev_from_hal(void *ctx)
{
	return (ctx);
}

/* ---- HAL implementation ---- */

static uint8_t
h_mmio_read8(void *ctx, size_t addr)
{
	return (*(volatile uint8_t *)addr);
}

static void
h_mmio_write8(void *ctx, size_t addr, uint8_t v)
{
	*(volatile uint8_t *)addr = v;
}

static uint16_t
h_mmio_read16(void *ctx, size_t addr)
{
	return (*(volatile uint16_t *)addr);
}

static void
h_mmio_write16(void *ctx, size_t addr, uint16_t v)
{
	*(volatile uint16_t *)addr = v;
}

static uint32_t
h_mmio_read32(void *ctx, size_t addr)
{
	return (*(volatile uint32_t *)addr);
}

static void
h_mmio_write32(void *ctx, size_t addr, uint32_t v)
{
	*(volatile uint32_t *)addr = v;
}

static uint32_t
h_pci_read_config(void *ctx, uint16_t off, uint8_t len)
{
	struct evcore_state *st = ev_from_hal(ctx);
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
h_pci_write_config(void *ctx, uint16_t off, uint8_t len, uint32_t v)
{
	struct evcore_state *st = ev_from_hal(ctx);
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

/*
 * DMA.
 *
 * The Rust core allocates many small buffers (queues, control messages, port rx/tx). Each
 * dma_alloc is satisfied from one large pre-allocated contiguous DMA region (a bump allocator),
 * so every buffer is physically contiguous and has a stable device-visible address. dma_free
 * is a no-op (the region is released at detach).
 */
#define EVCORE_DMA_SIZE (1024 * 1024)
static kmutex_t evcore_dma_lock;
static uint8_t *evcore_dma_base;
static uint64_t evcore_dma_pa;
static size_t evcore_dma_off;
static size_t evcore_dma_limit;

static int
h_dma_alloc(void *ctx, size_t len, size_t align, struct DmaBuf *out)
{
	size_t at, a;

	if (align < 64)
		align = 64;
	if (len == 0)
		return (0);
	mutex_enter(&evcore_dma_lock);
	a = (align + 63) & ~(size_t)63;
	at = (evcore_dma_off + a - 1) & ~(a - 1);
	if (at + len > evcore_dma_limit) {
		mutex_exit(&evcore_dma_lock);
		return (0);
	}
	evcore_dma_off = at + len;
	bzero(evcore_dma_base + at, len);
	mutex_exit(&evcore_dma_lock);
	out->virt = evcore_dma_base + at;
	out->dma = evcore_dma_pa + at;
	out->len = len;
	return (1);
}

static void
h_dma_free(void *ctx, const struct DmaBuf *b)
{
	(void)ctx;
	(void)b;
}

static void
h_dma_sync_for_device(void *ctx, const struct DmaBuf *b)
{
	struct evcore_state *st = ev_from_hal(ctx);
	if (st->dma_h != NULL && b->virt >= evcore_dma_base &&
	    b->virt < evcore_dma_base + evcore_dma_limit)
		(void) ddi_dma_sync(st->dma_h, (off_t)(b->virt - evcore_dma_base),
		    b->len, DDI_DMA_SYNC_FORDEV);
}

static void
h_dma_sync_for_cpu(void *ctx, const struct DmaBuf *b)
{
	struct evcore_state *st = ev_from_hal(ctx);
	if (st->dma_h != NULL && b->virt >= evcore_dma_base &&
	    b->virt < evcore_dma_base + evcore_dma_limit)
		(void) ddi_dma_sync(st->dma_h, (off_t)(b->virt - evcore_dma_base),
		    b->len, DDI_DMA_SYNC_FORCPU);
}

static uint64_t
h_now_us(void *ctx)
{
	(void)ctx;
	return ((uint64_t)(gethrtime() / 1000));
}

static void
h_delay_us(void *ctx, uint32_t us)
{
	(void)ctx;
	if (us > 1000) {
		delay(drv_usectohz(us));
	} else {
		drv_usecwait(us);
	}
}

static size_t
h_page_size(void *ctx)
{
	(void)ctx;
	return (PAGESIZE);
}

static void
h_log(void *ctx, uint8_t level, const uint8_t *msg, size_t len)
{
	char buf[240];
	size_t n = len < sizeof (buf) - 1 ? len : sizeof (buf) - 1;

	(void)ctx;
	(void)level;
	bcopy(msg, buf, n);
	buf[n] = 0;
	cmn_err(CE_NOTE, "evcore: %s", buf);
}

/* ---- FileOpsTable over illumos VFS ---- */

static int
ev_path(const uint8_t *p, size_t n, char *out, size_t cap)
{
	if (n == 0 || n >= cap)
		return (EINVAL);
	bcopy(p, out, n);
	out[n] = 0;
	return (0);
}

/*
 * Resolve a path to a vnode. Directories are opened with VDIROPEN so that filesystems allow
 * them to be held; files are opened read/write with the usual illumos file flags.
 */
static int
ev_lookup(const char *p, int flags, vnode_t **vpp)
{
	int error;
	vnode_t *vp = NULL;

	error = vn_open((char *)p, UIO_SYSSPACE, flags, 0644, &vp,
	    flags & FCREAT ? CRCREAT : 0, 0);
	if (error != 0)
		return (error);
	*vpp = vp;
	return (0);
}

static void
ev_release(vnode_t *vp, int flags)
{
	if ((flags & FWRITE) != 0)
		(void) VOP_FSYNC(vp, FSYNC, kcred, NULL);
	(void) VOP_CLOSE(vp, flags, 1, 0, kcred, NULL);
	VN_RELE(vp);
}

static int32_t
ops_read_file(void *ctx, const uint8_t *path, size_t plen, uint64_t off,
    uint8_t *buf, size_t len)
{
	char p[512];
	vnode_t *vp;
	ssize_t resid = 0;
	int error;

	(void)ctx;
	if (ev_path(path, plen, p, sizeof (p)) != 0)
		return (-EINVAL);
	if ((error = ev_lookup(p, FREAD, &vp)) != 0)
		return (-error);
	error = vn_rdwr(UIO_READ, vp, (caddr_t)buf, len, (offset_t)off,
	    UIO_SYSSPACE, 0, (rlim64_t)MAXOFFSET_T, kcred, &resid);
	ev_release(vp, FREAD);
	if (error != 0)
		return (-error);
	return ((int32_t)(len - resid));
}

static int32_t
ops_write_file(void *ctx, const uint8_t *path, size_t plen, uint64_t off,
    const uint8_t *data, size_t len)
{
	char p[512];
	vnode_t *vp;
	ssize_t resid = 0;
	int error;

	(void)ctx;
	if (ev_path(path, plen, p, sizeof (p)) != 0)
		return (-EINVAL);
	if ((error = ev_lookup(p, FWRITE | FCREAT, &vp)) != 0)
		return (-error);
	error = vn_rdwr(UIO_WRITE, vp, (caddr_t)(uintptr_t)data, len, (offset_t)off,
	    UIO_SYSSPACE, 0, (rlim64_t)MAXOFFSET_T, kcred, &resid);
	ev_release(vp, FWRITE);
	if (error != 0)
		return (-error);
	return ((int32_t)(len - resid));
}

static int32_t
ops_stat_file(void *ctx, const uint8_t *path, size_t plen, uint64_t *size,
    uint32_t *mode, uint64_t *mtime, uint8_t *is_dir, uint8_t *symlink)
{
	char p[512];
	vnode_t *vp;
	vattr_t va;
	int error;

	(void)ctx;
	if (ev_path(path, plen, p, sizeof (p)) != 0)
		return (-EINVAL);
	if ((error = lookupname(p, UIO_SYSSPACE, NOFOLLOW, NULL, &vp)) != 0)
		return (-error);
	bzero(&va, sizeof (va));
	va.va_mask = AT_SIZE | AT_MODE | AT_TYPE | AT_MTIME;
	error = fop_getattr(vp, &va, 0, kcred, NULL);
	VN_RELE(vp);
	if (error != 0)
		return (-error);
	*size = (uint64_t)va.va_size;
	*mode = (uint32_t)va.va_mode | (va.va_type == VDIR ? S_IFDIR : (va.va_type == VLNK ? S_IFLNK : S_IFREG));
	*mtime = (uint64_t)va.va_mtime.tv_sec;
	*is_dir = (va.va_type == VDIR) ? 1 : 0;
	*symlink = (va.va_type == VLNK) ? 1 : 0;
	return (0);
}

static int32_t
ops_list_dir(void *ctx, const uint8_t *path, size_t plen, uint8_t *out, size_t cap)
{
	char p[512];
	vnode_t *vp;
	char *dbuf;
	uio_t uio;
	iovec_t iov;
	int error, eof;
	size_t pos;
	uint32_t count;

	(void)ctx;
	if (ev_path(path, plen, p, sizeof (p)) != 0)
		return (-EINVAL);
	if (cap < 4)
		return (-EINVAL);
	if ((error = lookupname(p, UIO_SYSSPACE, FOLLOW, NULL, &vp)) != 0)
		return (-error);
	dbuf = kmem_alloc(8192, KM_SLEEP);
	bzero(&uio, sizeof (uio));
	iov.iov_base = dbuf;
	iov.iov_len = 8192;
	uio.uio_iov = &iov;
	uio.uio_iovcnt = 1;
	uio.uio_resid = 8192;
	uio.uio_segflg = UIO_SYSSPACE;
	uio.uio_offset = 0;
	eof = 0;
	error = fop_readdir(vp, &uio, kcred, &eof, NULL, 0);
	VN_RELE(vp);
	if (error != 0) {
		kmem_free(dbuf, 8192);
		return (-error);
	}
	pos = 4;
	count = 0;
	{
		caddr_t q = dbuf;
		caddr_t end = dbuf + (8192 - uio.uio_resid);
		while (q + (uintptr_t)&((dirent_t *)0)->d_name < end) {
			dirent_t *dp = (dirent_t *)q;
			size_t nl;

			if (dp->d_reclen == 0 || (caddr_t)dp + dp->d_reclen > end)
				break;
			nl = strlen(dp->d_name);
			if (strcmp(dp->d_name, ".") != 0 &&
			    strcmp(dp->d_name, "..") != 0 && nl > 0) {
				uint32_t l;
				if (pos + 4 + nl > cap) {
					error = ENOMEM;
					break;
				}
				l = (uint32_t)nl;
				bcopy(&l, out + pos, 4);
				pos += 4;
				bcopy(dp->d_name, out + pos, nl);
				pos += nl;
				count++;
			}
			q += dp->d_reclen;
		}
	}
	kmem_free(dbuf, 8192);
	if (error != 0)
		return (-error);
	bcopy(&count, out, 4);
	return ((int32_t)pos);
}


static struct FileOpsTable evcore_ops = {
	.ctx = NULL,
	.read_file = ops_read_file,
	.write_file = ops_write_file,
	.stat_file = ops_stat_file,
	.list_dir = ops_list_dir,
};

/* ---- polling taskq ---- */

/*
 * Poll loop, run as the single taskq worker for this instance. The taskqueue has one worker
 * thread; the Rust core's state machine is only touched from this thread.
 */
static void
evcore_poll_loop(void *arg)
{
	struct evcore_state *st = arg;

	for (;;) {
		mutex_enter(&st->lock);
		if (st->stopped) {
			cv_broadcast(&st->cv);
			mutex_exit(&st->lock);
			break;
		}
		mutex_exit(&st->lock);
		virtio_serial_poll();
		(void) virtio_rpc_poll();
		delay(drv_usectohz(1000));
	}
}

/* ---- BAR / PCI probing ---- */

static uint_t
ev_bar_rnumber(dev_info_t *dip, uint_t bar)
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
ev_map_bars(struct evcore_state *st)
{
	dev_info_t *dip = st->dip;
	ddi_device_acc_attr_t attr = {
		.devacc_attr_version = DDI_DEVICE_ATTR_V1,
		.devacc_attr_endian_flags = DDI_NEVERSWAP_ACC,
		.devacc_attr_dataorder = DDI_STORECACHING_OK_ACC,
		.devacc_attr_access = DDI_DEFAULT_ACC
	};
	int i;

	for (i = 0; i < EVCORE_BARS; i++) {
		uint32_t v;
		uint_t rn;
		caddr_t va;
		uint64_t size;
		ddi_acc_handle_t h;

		v = pci_config_get32(st->pci_h, PCI_CONF_BASE0 + i * 4);
		if ((v & 1) != 0)
			continue;
		if (v == 0 || v == 0xffffffff)
			continue;
		rn = ev_bar_rnumber(dip, i);
		if (rn == (uint_t)-1) {
			cmn_err(CE_WARN, "evcore: no reg property for BAR%d", i);
			return (DDI_FAILURE);
		}
		size = 0;
		if (((v >> 1) & 3) == 2) {
			/* 64-bit BAR: the reg property entry size is 64-bit wide. */
			size = ((uint64_t)pci_config_get32(st->pci_h,
			    PCI_CONF_BASE0 + (i + 1) * 4) << 32) |
			    (v & ~0xfULL);
		} else {
			size = v & ~0xfULL;
		}
		if (ddi_regs_map_setup(dip, rn, &va, 0, 0, &attr, &h) != DDI_SUCCESS) {
			cmn_err(CE_WARN, "evcore: ddi_regs_map_setup BAR%d failed", i);
			return (DDI_FAILURE);
		}
		st->bars[i].h = h;
		st->bars[i].va = va;
		cmn_err(CE_NOTE, "evcore: BAR%d rn=%u -> %p", i, rn, va);
		if (((v >> 1) & 3) == 2 && i + 1 < EVCORE_BARS) {
			st->bars[i + 1].va = va;
			i++;
		}
	}
	return (DDI_SUCCESS);
}

static void
ev_unmap_bars(struct evcore_state *st)
{
	int i;

	for (i = 0; i < EVCORE_BARS; i++) {
		if (st->bars[i].h != NULL) {
			ddi_regs_map_free(&st->bars[i].h);
			st->bars[i].h = NULL;
			st->bars[i].va = NULL;
		}
	}
}

static int
ev_alloc_dma(struct evcore_state *st)
{
	dev_info_t *dip = st->dip;
	ddi_dma_attr_t attr = {
		.dma_attr_version = DMA_ATTR_V0,
		.dma_attr_addr_lo = 0,
		.dma_attr_addr_hi = 0xFFFFFFFFFFFFFFFFULL,
		.dma_attr_count_max = EVCORE_DMA_SIZE,
		.dma_attr_align = 1,
		.dma_attr_burstsizes = 1,
		.dma_attr_minxfer = 1,
		.dma_attr_maxxfer = EVCORE_DMA_SIZE,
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
		cmn_err(CE_WARN, "evcore: ddi_dma_alloc_handle failed");
		return (DDI_FAILURE);
	}
	r = ddi_dma_mem_alloc(st->dma_h, EVCORE_DMA_SIZE, &acc,
	    DDI_DMA_CONSISTENT | DDI_DMA_STREAMING, DDI_DMA_SLEEP, NULL,
	    &st->dma_va, &st->dma_real, &st->dma_acc);
	if (r != DDI_SUCCESS) {
		cmn_err(CE_WARN, "evcore: ddi_dma_mem_alloc failed %d", r);
		return (DDI_FAILURE);
	}
	bzero(st->dma_va, st->dma_real);
	r = ddi_dma_addr_bind_handle(st->dma_h, NULL, st->dma_va,
	    st->dma_real, DDI_DMA_RDWR | DDI_DMA_CONSISTENT, DDI_DMA_SLEEP,
	    NULL, &cookie, &ncookie);
	if (r != DDI_DMA_MAPPED) {
		cmn_err(CE_WARN, "evcore: ddi_dma_addr_bind_handle failed %d", r);
		return (DDI_FAILURE);
	}
	evcore_dma_base = (uint8_t *)st->dma_va;
	evcore_dma_pa = (uint64_t)cookie.dmac_laddress;
	evcore_dma_off = 0;
	evcore_dma_limit = EVCORE_DMA_SIZE;
	return (DDI_SUCCESS);
}

/* ---- dev_ops ---- */

static int
evcore_attach(dev_info_t *dip, ddi_attach_cmd_t cmd)
{
	struct evcore_state *st;
	struct BarMap bars;
	uint16_t vid, did;
	int i, rc, inst;

	if (cmd != DDI_ATTACH)
		return (DDI_FAILURE);
	inst = ddi_get_instance(dip);
	if (inst < 0 || inst >= EVCORE_MAX)
		return (DDI_FAILURE);
	st = &evcore_states[inst];
	mutex_enter(&evcore_attach_lock);
	if (st->attached) {
		/* The device is already running; devfsadm may call attach() again. */
		mutex_exit(&evcore_attach_lock);
		return (DDI_SUCCESS);
	}
	mutex_init(&st->lock, NULL, MUTEX_DRIVER, NULL);
	cv_init(&st->cv, NULL, CV_DRIVER, NULL);
	st->dip = dip;
	st->instance = inst;

	if (pci_config_setup(dip, &st->pci_h) != DDI_SUCCESS) {
		cmn_err(CE_WARN, "evcore: pci_config_setup failed");
		mutex_exit(&evcore_attach_lock);
		return (DDI_FAILURE);
	}
	vid = pci_config_get16(st->pci_h, PCI_CONF_VENID);
	did = pci_config_get16(st->pci_h, PCI_CONF_DEVID);
	cmn_err(CE_NOTE, "evcore: vendor=%x device=%x", vid, did);
	if (vid != 0x1af4 || did != 0x1043) {
		pci_config_teardown(&st->pci_h);
		mutex_exit(&evcore_attach_lock);
		return (DDI_FAILURE);
	}

	/*
	 * Disable legacy INTx and MSI/MSI-X: the polled core does not use interrupts, and an
	 * unhandled level interrupt from the device causes an interrupt storm on Solaris.
	 */
	{
		uint16_t cmd = pci_config_get16(st->pci_h, PCI_CONF_COMM);
		uint8_t cap = pci_config_get8(st->pci_h, PCI_CONF_CAP_PTR);

		pci_config_put16(st->pci_h, PCI_CONF_COMM, cmd | 0x0406);
		while (cap != 0 && cap >= 0x40) {
			uint8_t id = pci_config_get8(st->pci_h, cap);
			uint8_t next = pci_config_get8(st->pci_h, cap + 1);

			if (id == 0x11) {	/* MSI-X */
				uint16_t ctl = pci_config_get16(st->pci_h, cap + 2);
				pci_config_put16(st->pci_h, cap + 2, ctl & ~0x8000);
			} else if (id == 0x05) {	/* MSI */
				uint16_t ctl = pci_config_get16(st->pci_h, cap + 2);
				pci_config_put16(st->pci_h, cap + 2, ctl & ~0x0001);
			}
			cap = next;
		}
	}

	if (ev_map_bars(st) != DDI_SUCCESS)
		goto fail;
	if (ev_alloc_dma(st) != DDI_SUCCESS)
		goto fail;

	bzero(&st->hal, sizeof (st->hal));
	st->hal.ctx = st;
	st->hal.mmio_read8 = h_mmio_read8;
	st->hal.mmio_write8 = h_mmio_write8;
	st->hal.mmio_read16 = h_mmio_read16;
	st->hal.mmio_write16 = h_mmio_write16;
	st->hal.mmio_read32 = h_mmio_read32;
	st->hal.mmio_write32 = h_mmio_write32;
	st->hal.pci_read_config = h_pci_read_config;
	st->hal.pci_write_config = h_pci_write_config;
	st->hal.dma_alloc = h_dma_alloc;
	st->hal.dma_free = h_dma_free;
	st->hal.dma_sync_for_device = h_dma_sync_for_device;
	st->hal.dma_sync_for_cpu = h_dma_sync_for_cpu;
	st->hal.now_us = h_now_us;
	st->hal.delay_us = h_delay_us;
	st->hal.page_size = h_page_size;
	st->hal.log = h_log;

	bzero(&bars, sizeof (bars));
	for (i = 0; i < EVCORE_BARS; i++)
		bars.bases[i] = (size_t)st->bars[i].va;

	rc = virtio_serial_init_pci(&st->hal, &bars);
	if (rc != 0) {
		cmn_err(CE_WARN, "evcore: virtio_serial_init_pci failed rc=%d", rc);
		goto fail;
	}
	cmn_err(CE_NOTE, "evcore: virtio-serial core initialised");

	for (i = 0; i < 2000; i++) {
		virtio_serial_poll();
		st->port = virtio_serial_port();
		if (st->port > 0)
			break;
		drv_usecwait(1000);
	}
	cmn_err(CE_NOTE, "evcore: port=%d", st->port);
	if (st->port <= 0)
		goto fail;

	rc = virtio_rpc_init(&evcore_ops, (const uint8_t *)"illumos",
	    (const uint8_t *)"fileos-illumos-1");
	if (rc != 0) {
		cmn_err(CE_WARN, "evcore: virtio_rpc_init failed rc=%d", rc);
		goto fail;
	}

	/*
	 * No dedicated kthread API is exported to modules; the poll loop runs as this instance's
	 * taskqueue worker. attach() returns immediately.
	 */
	st->tq = ddi_taskq_create(dip, "evcore", 1, TASKQ_DEFAULTPRI, 0);
	if (st->tq == NULL) {
		cmn_err(CE_WARN, "evcore: ddi_taskq_create failed");
		goto fail;
	}
	st->attached = 1;
	evcore_ndev++;
	ddi_report_dev(dip);
	(void) ddi_taskq_dispatch(st->tq, evcore_poll_loop, st, TQ_SLEEP);
	cmn_err(CE_NOTE, "evcore: RPC server running on virtio-serial port %d", st->port);
	mutex_exit(&evcore_attach_lock);
	return (DDI_SUCCESS);

fail:
	ev_unmap_bars(st);
	if (st->dma_h != NULL) {
		ddi_dma_free_handle(&st->dma_h);
		st->dma_h = NULL;
	}
	pci_config_teardown(&st->pci_h);
	mutex_exit(&evcore_attach_lock);
	return (DDI_FAILURE);
}

static int
evcore_detach(dev_info_t *dip, ddi_detach_cmd_t cmd)
{
	struct evcore_state *st;
	int inst;

	if (cmd != DDI_DETACH)
		return (DDI_FAILURE);
	inst = ddi_get_instance(dip);
	if (inst < 0 || inst >= EVCORE_MAX)
		return (DDI_FAILURE);
	st = &evcore_states[inst];
	mutex_enter(&evcore_attach_lock);
	if (st->tq != NULL) {
		mutex_enter(&st->lock);
		st->attached = 0;
		st->stopped = 1;
		cv_broadcast(&st->cv);
		mutex_exit(&st->lock);
		ddi_taskq_wait(st->tq);
		ddi_taskq_destroy(st->tq);
		st->tq = NULL;
	} else {
		st->attached = 0;
	}
	if (st->port > 0)
		virtio_serial_shutdown();
	ev_unmap_bars(st);
	if (st->dma_h != NULL) {
		ddi_dma_free_handle(&st->dma_h);
		st->dma_h = NULL;
	}
	if (st->pci_h != NULL) {
		pci_config_teardown(&st->pci_h);
		st->pci_h = NULL;
	}
	evcore_ndev--;
	mutex_exit(&evcore_attach_lock);
	return (DDI_SUCCESS);
}

static int
evcore_getinfo(dev_info_t *dip, ddi_info_cmd_t infocmd, void *arg, void **result)
{
	*result = NULL;
	return (DDI_FAILURE);
}


/* ---- direct virtio-blk probe (bypassing driver binding) ---- */

struct evcore_blk_walk {
	dev_info_t *dip;
};

static int
evcore_blk_walk_cb(dev_info_t *dip, void *arg)
{
	struct evcore_blk_walk *w = arg;
	int vid, did;

	vid = ddi_prop_get_int(DDI_DEV_T_ANY, dip, DDI_PROP_DONTPASS,
	    "vendor-id", -1);
	if (vid != 0x1af4)
		return (DDI_WALK_CONTINUE);
	did = ddi_prop_get_int(DDI_DEV_T_ANY, dip, DDI_PROP_DONTPASS,
	    "device-id", -1);
	if (did == 0x1042) {
		w->dip = dip;
		return (DDI_WALK_TERMINATE);
	}
	return (DDI_WALK_CONTINUE);
}

static void
evcore_blk_probe(dev_info_t *dip)
{
	static struct evcore_state bst;
	struct BarMap bars;
	uint64_t cap, feats;
	uint32_t bs;
	uint8_t buf[512], cmp[512];
	int32_t rn, wn, fl, rn2;
	size_t mi;
	int i, match = 1;
	static const char msg[] = "BLK-WRITE-TEST-SOLARIS";

	bzero(&bst, sizeof (bst));
	bst.dip = dip;
	if (pci_config_setup(dip, &bst.pci_h) != DDI_SUCCESS) {
		cmn_err(CE_WARN, "evcore: blk pci_config_setup failed");
		return;
	}
	if (ev_map_bars(&bst) != DDI_SUCCESS) {
		pci_config_teardown(&bst.pci_h);
		return;
	}
	if (ev_alloc_dma(&bst) != DDI_SUCCESS) {
		ev_unmap_bars(&bst);
		pci_config_teardown(&bst.pci_h);
		return;
	}
	bst.hal.ctx = &bst;
	bst.hal.mmio_read8 = h_mmio_read8;
	bst.hal.mmio_write8 = h_mmio_write8;
	bst.hal.mmio_read16 = h_mmio_read16;
	bst.hal.mmio_write16 = h_mmio_write16;
	bst.hal.mmio_read32 = h_mmio_read32;
	bst.hal.mmio_write32 = h_mmio_write32;
	bst.hal.pci_read_config = h_pci_read_config;
	bst.hal.pci_write_config = h_pci_write_config;
	bst.hal.dma_alloc = h_dma_alloc;
	bst.hal.dma_free = h_dma_free;
	bst.hal.dma_sync_for_device = h_dma_sync_for_device;
	bst.hal.dma_sync_for_cpu = h_dma_sync_for_cpu;
	bst.hal.now_us = h_now_us;
	bst.hal.delay_us = h_delay_us;
	bst.hal.page_size = h_page_size;
	bst.hal.log = h_log;
	bzero(&bars, sizeof (bars));
	for (i = 0; i < EVCORE_BARS; i++)
		bars.bases[i] = (size_t)bst.bars[i].va;

	if (virtio_blk_init_pci(&bst.hal, &bars) != 0) {
		cmn_err(CE_WARN, "evcore: blk virtio_blk_init_pci failed");
		goto out;
	}
	cap = virtio_blk_capacity();
	bs = virtio_blk_block_size();
	feats = virtio_blk_features();
	cmn_err(CE_NOTE, "evcore: blk cap=%llu blksize=%u feats=0x%llx",
	    (unsigned long long)cap, bs, (unsigned long long)feats);
	bzero(buf, sizeof (buf));
	rn = virtio_blk_read(0, buf, 512);
	bzero(buf, sizeof (buf));
	bcopy(msg, buf, sizeof (msg));
	wn = virtio_blk_write(8, buf, 512);
	fl = virtio_blk_flush();
	bzero(cmp, sizeof (cmp));
	rn2 = virtio_blk_read(8, cmp, 512);
	cmn_err(CE_NOTE, "evcore: blk read0=%d write=%d flush=%d readback=%d data=%.24s",
	    rn, wn, fl, rn2, cmp);
	for (mi = 0; mi < sizeof (msg); mi++) {
		if (cmp[mi] != (uint8_t)msg[mi]) {
			match = 0;
			break;
		}
	}
	if (rn == 512 && wn == 512 && fl == 0 && rn2 == 512 && match)
		cmn_err(CE_NOTE, "evcore: BLK_TEST PASS");
	else
		cmn_err(CE_NOTE, "evcore: BLK_TEST FAIL");
	virtio_blk_shutdown();
out:
	ev_unmap_bars(&bst);
	if (bst.dma_h != NULL)
		ddi_dma_free_handle(&bst.dma_h);
	pci_config_teardown(&bst.pci_h);
}

static struct dev_ops evcore_ops_dev = {
	.devo_rev = DEVO_REV,
	.devo_refcnt = 0,
	.devo_getinfo = evcore_getinfo,
	.devo_identify = nulldev,
	.devo_probe = nulldev,
	.devo_attach = evcore_attach,
	.devo_detach = evcore_detach,
	.devo_reset = nodev,
	.devo_cb_ops = NULL,
	.devo_bus_ops = NULL,
	.devo_power = NULL,
	.devo_quiesce = ddi_quiesce_not_supported,
};

static struct modldrv evcore_modldrv = {
	.drv_modops = &mod_driverops,
	.drv_linkinfo = "easy-vm-virtio Rust core virtio-serial/blk",
	.drv_dev_ops = &evcore_ops_dev
};

static struct modlinkage evcore_modlinkage = {
	.ml_rev = MODREV_1,
	.ml_linkage = { &evcore_modldrv, NULL }
};

int
_init(void)
{
	int err;

	mutex_init(&evcore_dma_lock, NULL, MUTEX_DRIVER, NULL);
	mutex_init(&evcore_attach_lock, NULL, MUTEX_DRIVER, NULL);
	err = mod_install(&evcore_modlinkage);
	if (err != 0) {
		mutex_destroy(&evcore_dma_lock);
		mutex_destroy(&evcore_attach_lock);
		return (err);
	}
	{
		struct evcore_blk_walk w;

		w.dip = NULL;
		ddi_walk_devs(ddi_root_node(), evcore_blk_walk_cb, &w);
		if (w.dip != NULL)
			evcore_blk_probe(w.dip);
	}
	return (0);
}

int
_fini(void)
{
	int err;

	if (evcore_ndev > 0)
		return (EBUSY);
	err = mod_remove(&evcore_modlinkage);
	if (err == 0) {
		mutex_destroy(&evcore_dma_lock);
		mutex_destroy(&evcore_attach_lock);
	}
	return (err);
}

int
_info(struct modinfo *modinfop)
{
	return (mod_info(&evcore_modlinkage, modinfop));
}
