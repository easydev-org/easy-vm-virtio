/*
 * NetBSD kernel shim for the portable Rust virtio core (virtio-core, no_std staticlib).
 *
 * A loadable MISC module (`evcore.kmod`, MODULE_CLASS_MISC) that locates the virtio-serial PCI
 * function (QEMU virtio-serial-pci-non-transitional, 1af4:1043) with pci_find_device1() and
 * implements the C `HalTable` using NetBSD primitives:
 *   - PCI config space via pci_conf_read() / pci_conf_write()
 *   - BAR mapping via x86_mem_add_mapping() (the pci BAR extent rejects the 64-bit BAR4
 *     above 4 GiB, so map it directly with pmap_kenter_ma + uvm_km_alloc)
 *   - DMA via a pre-mapped contiguous bus_dma region + bump allocator
 *   - time via getbinuptime() and delay()
 *   - polling kthread + kernel VFS calls (vn_open / vn_rdwr / VOP_GETATTR / VOP_READDIR /
 *     vn_close) for the private EVRP RPC protocol over the named virtio-serial port.
 *
 * MISC module (not MODULE_CLASS_DRIVER) because the built-in virtio_pci driver matches the
 * whole 0x1040..0x107f range and viocon(4) is built in; config_detach() cannot evict it.
 *
 * Build: see Makefile (uses the NetBSD cross toolchain and an EASYFSMOD kernel build dir).
 * Load with `modload ./evcore.kmod`.
 */
#include <sys/cdefs.h>
__KERNEL_RCSID(0, "$NetBSD$");

#include <sys/param.h>
#include <sys/types.h>
#include <sys/conf.h>
#include <sys/device.h>
#include <sys/kernel.h>
#include <sys/kmem.h>
#include <sys/lwp.h>
#include <sys/malloc.h>
#include <sys/module.h>
#include <sys/mutex.h>
#include <sys/proc.h>
#include <sys/kthread.h>
#include <sys/kauth.h>
#include <sys/systm.h>
#include <sys/fcntl.h>
#include <sys/vnode.h>
#include <sys/namei.h>
#include <sys/uio.h>
#include <sys/stat.h>
#include <sys/dirent.h>
#include <sys/kauth.h>
#include <sys/time.h>
#include <dev/pci/pcireg.h>
#include <dev/pci/pcivar.h>
#include <dev/pci/pcidevs.h>

#include <arch/x86/include/cpu.h>

#include <prop/proplib.h>
#include <uvm/uvm_extern.h>
#include <machine/pmap.h>

extern int x86_mem_add_mapping(bus_addr_t, bus_size_t, int, bus_space_handle_t *);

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

/* ---- per-instance state ---- */

#define EVCORE_BARS 6
#define EVCORE_DMA_SIZE (1024 * 1024)

struct evcore_bar {
	bus_space_tag_t tag;
	bus_space_handle_t handle;
	bus_size_t size;
	void *va;
};

struct evcore_softc {
	device_t dev;
	struct pci_attach_args pa;
	pci_chipset_tag_t pa_pc;
	pcitag_t pa_tag;
	struct evcore_bar bars[EVCORE_BARS];

	/* One contiguous DMA region for all queues and buffers. */
	bus_dma_tag_t dmat;
	bus_dmamap_t dmamap;
	void *dma_va;
	bus_addr_t dma_pa;
	size_t dma_len;

	int attached;
	int port;
	lwp_t *lwp;
	kmutex_t lock;
	kcondvar_t cv;
	int stopped;

	struct HalTable hal;
};

static kmutex_t evcore_dma_lock;

static inline uint64_t
ev_rdtsc_ns(void)
{
	struct bintime bt;

	getbinuptime(&bt);
	return ((uint64_t)bt.sec * 1000000000ULL + ((uint64_t)bt.frac >> 32));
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
	struct evcore_softc *sc = ctx;
	pcireg_t v;

	v = pci_conf_read(sc->pa.pa_pc, sc->pa.pa_tag, off & ~3);
	if (len == 1)
		return ((v >> ((off & 3) * 8)) & 0xff);
	if (len == 2)
		return ((v >> ((off & 3) * 8)) & 0xffff);
	return (v);
}

static void
h_pci_write_config(void *ctx, uint16_t off, uint8_t len, uint32_t val)
{
	struct evcore_softc *sc = ctx;
	pcireg_t v, mask;

	v = pci_conf_read(sc->pa.pa_pc, sc->pa.pa_tag, off & ~3);
	if (len == 1) {
		mask = 0xffu << ((off & 3) * 8);
		v = (v & ~mask) | ((val << ((off & 3) * 8)) & mask);
	} else if (len == 2) {
		mask = 0xffffu << ((off & 3) * 8);
		v = (v & ~mask) | ((val << ((off & 3) * 8)) & mask);
	} else {
		v = val;
	}
	pci_conf_write(sc->pa.pa_pc, sc->pa.pa_tag, off & ~3, v);
}

static int
h_dma_alloc(void *ctx, size_t len, size_t align, struct DmaBuf *out)
{
	struct evcore_softc *sc = ctx;
	static size_t off;
	size_t at, a;

	if (align < 64)
		align = 64;
	if (len == 0)
		return (0);
	mutex_enter(&evcore_dma_lock);
	a = (align + 63) & ~(size_t)63;
	at = (off + a - 1) & ~(a - 1);
	if (sc->dma_va == NULL || at + len > sc->dma_len) {
		mutex_exit(&evcore_dma_lock);
		return (0);
	}
	off = at + len;
	memset((char *)sc->dma_va + at, 0, len);
	mutex_exit(&evcore_dma_lock);
	out->virt = (uint8_t *)sc->dma_va + at;
	out->dma = (uint64_t)sc->dma_pa + at;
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
	struct evcore_softc *sc = ctx;

	if (sc->dmat != NULL && sc->dma_va != NULL &&
	    b->virt >= (uint8_t *)sc->dma_va &&
	    b->virt < (uint8_t *)sc->dma_va + sc->dma_len)
		bus_dmamap_sync(sc->dmat, sc->dmamap,
		    (bus_size_t)(b->virt - (uint8_t *)sc->dma_va), b->len,
		    BUS_DMASYNC_PREWRITE);
}

static void
h_dma_sync_for_cpu(void *ctx, const struct DmaBuf *b)
{
	struct evcore_softc *sc = ctx;

	if (sc->dmat != NULL && sc->dma_va != NULL &&
	    b->virt >= (uint8_t *)sc->dma_va &&
	    b->virt < (uint8_t *)sc->dma_va + sc->dma_len)
		bus_dmamap_sync(sc->dmat, sc->dmamap,
		    (bus_size_t)(b->virt - (uint8_t *)sc->dma_va), b->len,
		    BUS_DMASYNC_POSTREAD);
}

static uint64_t
h_now_us(void *ctx)
{
	(void)ctx;
	return (ev_rdtsc_ns() / 1000ULL);
}

static void
h_delay_us(void *ctx, uint32_t us)
{
	(void)ctx;
	delay(us);
}

static size_t
h_page_size(void *ctx)
{
	(void)ctx;
	return (PAGE_SIZE);
}

static void
h_log(void *ctx, uint8_t level, const uint8_t *msg, size_t len)
{
	char buf[240];
	size_t n = len < sizeof(buf) - 1 ? len : sizeof(buf) - 1;

	(void)ctx;
	(void)level;
	memcpy(buf, msg, n);
	buf[n] = 0;
	printf("evcore: %s\n", buf);
}

/* ---- FileOpsTable over NetBSD VFS ---- */

static int
ev_path(const uint8_t *p, size_t n, char *out, size_t cap)
{
	if (n == 0 || n >= cap)
		return (EINVAL);
	memcpy(out, p, n);
	out[n] = 0;
	return (0);
}

static int32_t
ops_read_file(void *ctx, const uint8_t *path, size_t plen, uint64_t off,
    uint8_t *buf, size_t len)
{
	struct pathbuf *pb;
	struct vnode *vp;
	struct lwp *l = curlwp;
	kauth_cred_t cred = l ? l->l_cred : kauth_cred_get();
	size_t resid = 0;
	int error;
	char p[512];
	off_t foff = (off_t)off;

	(void)ctx;
	if (ev_path(path, plen, p, sizeof(p)) != 0)
		return (-EINVAL);
	pb = pathbuf_create(p);
	if (pb == NULL)
		return (-ENOMEM);
	error = vn_open(NULL, pb, 0, FREAD, 0, &vp, NULL, NULL);
	pathbuf_destroy(pb);
	if (error != 0)
		return (-error);
	VOP_UNLOCK(vp);
	error = vn_rdwr(UIO_READ, vp, (void *)buf, len, foff, UIO_SYSSPACE,
	    IO_NODELOCKED, cred, &resid, l);
	(void)vn_close(vp, FREAD, cred);
	if (error != 0)
		return (-error);
	return ((int32_t)(len - resid));
}

static int32_t
ops_write_file(void *ctx, const uint8_t *path, size_t plen, uint64_t off,
    const uint8_t *data, size_t len)
{
	struct pathbuf *pb;
	struct vnode *vp;
	struct lwp *l = curlwp;
	kauth_cred_t cred = l ? l->l_cred : kauth_cred_get();
	size_t resid = 0;
	int error;
	char p[512];
	off_t foff = (off_t)off;

	(void)ctx;
	if (ev_path(path, plen, p, sizeof(p)) != 0)
		return (-EINVAL);
	pb = pathbuf_create(p);
	if (pb == NULL)
		return (-ENOMEM);
	error = vn_open(NULL, pb, 0, FREAD | FWRITE | O_CREAT, 0644, &vp,
	    NULL, NULL);
	pathbuf_destroy(pb);
	if (error != 0)
		return (-error);
	VOP_UNLOCK(vp);
	error = vn_rdwr(UIO_WRITE, vp, (void *)(uintptr_t)data, len, foff,
	    UIO_SYSSPACE, IO_NODELOCKED, cred, &resid, l);
	(void)vn_close(vp, FREAD | FWRITE, cred);
	if (error != 0)
		return (-error);
	return ((int32_t)(len - resid));
}

static int32_t
ops_stat_file(void *ctx, const uint8_t *path, size_t plen, uint64_t *size,
    uint32_t *mode, uint64_t *mtime, uint8_t *is_dir, uint8_t *symlink)
{
	struct vnode *vp;
	struct vattr va;
	int error;
	char p[512];

	(void)ctx;
	if (ev_path(path, plen, p, sizeof(p)) != 0)
		return (-EINVAL);
	error = namei_simple_kernel(p, NSM_FOLLOW_NOEMULROOT, &vp);
	if (error != 0)
		return (-error);
	memset(&va, 0, sizeof(va));
	error = VOP_GETATTR(vp, &va, kauth_cred_get());
	vrele(vp);
	if (error != 0)
		return (-error);
	*size = (uint64_t)va.va_size;
	*mode = (uint32_t)va.va_mode | (va.va_type == VDIR ? S_IFDIR : S_IFREG);
	*mtime = (uint64_t)va.va_mtime.tv_sec;
	*is_dir = (va.va_type == VDIR) ? 1 : 0;
	*symlink = 0;
	return (0);
}

static int32_t
ops_list_dir(void *ctx, const uint8_t *path, size_t plen, uint8_t *out,
    size_t cap)
{
	struct vnode *vp;
	struct iovec iov;
	struct uio uio;
	int error, eofflag = 0;
	char p[512];
	char *dbuf;
	size_t pos;
	uint32_t count;

	(void)ctx;
	if (ev_path(path, plen, p, sizeof(p)) != 0)
		return (-EINVAL);
	if (cap < 4)
		return (-EINVAL);
	error = namei_simple_kernel(p, NSM_FOLLOW_NOEMULROOT, &vp);
	if (error != 0)
		return (-error);
	if (vp->v_type != VDIR) {
		vrele(vp);
		return (-ENOTDIR);
	}
	dbuf = kmem_alloc(8192, KM_SLEEP);
	memset(&uio, 0, sizeof(uio));
	iov.iov_base = dbuf;
	iov.iov_len = 8192;
	uio.uio_iov = &iov;
	uio.uio_iovcnt = 1;
	uio.uio_resid = 8192;
	uio.uio_offset = 0;
	uio.uio_rw = UIO_READ;
	UIO_SETUP_SYSSPACE(&uio);
	vn_lock(vp, LK_EXCLUSIVE | LK_RETRY);
	error = VOP_READDIR(vp, &uio, kauth_cred_get(), &eofflag, NULL, NULL);
	VOP_UNLOCK(vp);
	vrele(vp);
	if (error != 0) {
		kmem_free(dbuf, 8192);
		return (-error);
	}
	pos = 4;
	count = 0;
	{
		char *q = dbuf;
		char *end = dbuf + (8192 - uio.uio_resid);
		while (q + (uintptr_t)&((struct dirent *)0)->d_name < end) {
			struct dirent *dp = (struct dirent *)q;
			size_t nl;
			uint32_t l;

			if (dp->d_reclen == 0 || q + dp->d_reclen > end)
				break;
			nl = strlen(dp->d_name);
			if (strcmp(dp->d_name, ".") != 0 &&
			    strcmp(dp->d_name, "..") != 0 && nl > 0) {
				if (pos + 4 + nl > cap) {
					error = ENOMEM;
					break;
				}
				l = (uint32_t)nl;
				memcpy(out + pos, &l, 4);
				pos += 4;
				memcpy(out + pos, dp->d_name, nl);
				pos += nl;
				count++;
			}
			q += dp->d_reclen;
		}
	}
	kmem_free(dbuf, 8192);
	if (error != 0)
		return (-error);
	memcpy(out, &count, 4);
	return ((int32_t)pos);
}


static struct FileOpsTable evcore_ops = {
	.ctx = NULL,
	.read_file = ops_read_file,
	.write_file = ops_write_file,
	.stat_file = ops_stat_file,
	.list_dir = ops_list_dir,
};

/* ---- polling kthread ---- */

static void
evcore_poll_thread(void *arg)
{
	struct evcore_softc *sc = arg;

	for (;;) {
		mutex_enter(&sc->lock);
		if (sc->stopped) {
			cv_broadcast(&sc->cv);
			mutex_exit(&sc->lock);
			break;
		}
		mutex_exit(&sc->lock);
		virtio_serial_poll();
		(void)virtio_rpc_poll();
		kpause("evcore", false, MAX(1, mstohz(1)), NULL);
	}
	kthread_exit(0);
}

/* ---- BAR mapping ---- */

static int
ev_map_bars(struct evcore_softc *sc)
{
	struct pci_attach_args *pa = &sc->pa;
	int i;

	for (i = 0; i < EVCORE_BARS; i++) {
		pcireg_t type, reg, addr_lo, addr_hi = 0;
		bus_space_tag_t tag;
		bus_space_handle_t handle;
		bus_addr_t base, size = 0;
		int is64;

		reg = PCI_BAR(i);
		if (pci_mapreg_probe(pa->pa_pc, pa->pa_tag, reg, &type) == 0)
			continue;
		if (PCI_MAPREG_TYPE(type) == PCI_MAPREG_TYPE_IO)
			continue;
		is64 = (type & 0x4) != 0;	/* PCI_MAPREG_MEM_TYPE_64BIT */
		addr_lo = pci_conf_read(pa->pa_pc, pa->pa_tag, reg);
		base = addr_lo & ~(pcireg_t)0xf;
		if (is64) {
			addr_hi = pci_conf_read(pa->pa_pc, pa->pa_tag, reg + 4);
			base |= (bus_addr_t)addr_hi << 32;
		}
		/* Size from the BAR mask read by pci_mapreg_probe-style probing. */
		size = 0;
		if (is64) {
			pcireg_t lo = addr_lo, hi = addr_hi, mlo, mhi;
			bus_addr_t mask;

			pci_conf_write(pa->pa_pc, pa->pa_tag, reg, 0xffffffff);
			pci_conf_write(pa->pa_pc, pa->pa_tag, reg + 4, 0xffffffff);
			mlo = pci_conf_read(pa->pa_pc, pa->pa_tag, reg);
			mhi = pci_conf_read(pa->pa_pc, pa->pa_tag, reg + 4);
			pci_conf_write(pa->pa_pc, pa->pa_tag, reg, lo);
			pci_conf_write(pa->pa_pc, pa->pa_tag, reg + 4, hi);
			mask = ((bus_addr_t)mhi << 32) | (mlo & ~(pcireg_t)0xf);
			size = (~mask) + 1;
		} else {
			pcireg_t m;
			pci_conf_write(pa->pa_pc, pa->pa_tag, reg, 0xffffffff);
			m = pci_conf_read(pa->pa_pc, pa->pa_tag, reg);
			pci_conf_write(pa->pa_pc, pa->pa_tag, reg, addr_lo);
			size = (~(m & ~(pcireg_t)0xf)) + 1;
		}
		tag = pa->pa_memt;
		if (x86_mem_add_mapping(base, size, 0, &handle) != 0) {
			printf("evcore: cannot map BAR%d base=0x%lx size=0x%lx\n",
			    i, (unsigned long)base, (unsigned long)size);
			return (EIO);
		}
		sc->bars[i].tag = tag;
		sc->bars[i].handle = handle;
		sc->bars[i].size = size;
		sc->bars[i].va = (void *)handle;
		if (is64 && i + 1 < EVCORE_BARS) {
			sc->bars[i + 1].va = sc->bars[i].va;
			sc->bars[i + 1].size = 0; /* marker: same as previous */
			i++;
		}
	}
	return (0);
}

static void
ev_unmap_bars(struct evcore_softc *sc)
{
	int i;

	for (i = 0; i < EVCORE_BARS; i++) {
		if (sc->bars[i].va != NULL && sc->bars[i].size != 0) {
			vaddr_t va = x86_trunc_page((vaddr_t)sc->bars[i].va);
			vaddr_t endva = x86_round_page((vaddr_t)sc->bars[i].va +
			    sc->bars[i].size);
			pmap_kremove(va, endva - va);
			pmap_update(pmap_kernel());
			uvm_km_free(kernel_map, va, endva - va,
			    UVM_KMF_VAONLY);
			sc->bars[i].va = NULL;
		}
	}
}

static int
ev_alloc_dma(struct evcore_softc *sc)
{
	struct pci_attach_args *pa = &sc->pa;
	int error, nsegs;
	bus_dma_segment_t seg;

	sc->dmat = pci_dma64_available(pa) ? pa->pa_dmat64 : pa->pa_dmat;
	if (bus_dmamap_create(sc->dmat, EVCORE_DMA_SIZE, 1, EVCORE_DMA_SIZE,
	    0, BUS_DMA_WAITOK | BUS_DMA_ALLOCNOW, &sc->dmamap) != 0) {
		printf("evcore: bus_dmamap_create failed\n");
		return (ENOMEM);
	}
	if (bus_dmamem_alloc(sc->dmat, EVCORE_DMA_SIZE, PAGE_SIZE, 0, &seg, 1,
	    &nsegs, BUS_DMA_WAITOK) != 0) {
		printf("evcore: bus_dmamem_alloc failed\n");
		return (ENOMEM);
	}
	if (bus_dmamem_map(sc->dmat, &seg, nsegs, EVCORE_DMA_SIZE, &sc->dma_va,
	    BUS_DMA_WAITOK | BUS_DMA_COHERENT) != 0) {
		printf("evcore: bus_dmamem_map failed\n");
		return (ENOMEM);
	}
	error = bus_dmamap_load(sc->dmat, sc->dmamap, sc->dma_va,
	    EVCORE_DMA_SIZE, NULL, BUS_DMA_WAITOK);
	if (error != 0) {
		printf("evcore: bus_dmamap_load failed %d\n", error);
		return (error);
	}
	sc->dma_pa = sc->dmamap->dm_segs[0].ds_addr;
	sc->dma_len = EVCORE_DMA_SIZE;
	return (0);
}


/* ---- module glue ---- */

struct evcore_find_arg {
	struct pci_attach_args *out;
	uint16_t product;
};

static int
evcore_find_pci(void *cookie, const struct pci_attach_args *pa)
{
	struct evcore_find_arg *arg = cookie;

	if (PCI_VENDOR(pa->pa_id) != PCI_VENDOR_QUMRANET)
		return (0);
	if (PCI_PRODUCT(pa->pa_id) != arg->product)
		return (0);
	*arg->out = *pa;
	return (1);
}

static void
evcore_attach(struct evcore_softc *sc, struct pci_attach_args *pa)
{
	struct BarMap bars;
	uint16_t vid, did;
	int i, rc;

	if (sc->attached)
		return;
	sc->pa = *pa;
	sc->dev = NULL;
	mutex_init(&sc->lock, MUTEX_DEFAULT, IPL_NONE);
	cv_init(&sc->cv, "evcore");

	vid = pci_conf_read(pa->pa_pc, pa->pa_tag, PCI_ID_REG) & 0xffff;
	did = (pci_conf_read(pa->pa_pc, pa->pa_tag, PCI_ID_REG) >> 16) & 0xffff;
	if (vid != 0x1af4 || (did != 0x1043 && did != 0x1042))
		return;

	if (ev_map_bars(sc) != 0)
		goto fail;
	if (ev_alloc_dma(sc) != 0)
		goto fail;

	memset(&sc->hal, 0, sizeof(sc->hal));
	sc->hal.ctx = sc;
	sc->hal.mmio_read8 = h_mmio_read8;
	sc->hal.mmio_write8 = h_mmio_write8;
	sc->hal.mmio_read16 = h_mmio_read16;
	sc->hal.mmio_write16 = h_mmio_write16;
	sc->hal.mmio_read32 = h_mmio_read32;
	sc->hal.mmio_write32 = h_mmio_write32;
	sc->hal.pci_read_config = h_pci_read_config;
	sc->hal.pci_write_config = h_pci_write_config;
	sc->hal.dma_alloc = h_dma_alloc;
	sc->hal.dma_free = h_dma_free;
	sc->hal.dma_sync_for_device = h_dma_sync_for_device;
	sc->hal.dma_sync_for_cpu = h_dma_sync_for_cpu;
	sc->hal.now_us = h_now_us;
	sc->hal.delay_us = h_delay_us;
	sc->hal.page_size = h_page_size;
	sc->hal.log = h_log;

	memset(&bars, 0, sizeof(bars));
	for (i = 0; i < EVCORE_BARS; i++)
		bars.bases[i] = (size_t)sc->bars[i].va;

	if (did == 0x1042) {
		uint64_t cap, feats;
		uint32_t bs;
		uint8_t buf[512], cmp[512];
		int32_t rn, wn, fl, rn2;
		size_t mi;
		int match = 1;
		static const char msg[] = "BLK-WRITE-TEST-NETBSD";

		rc = virtio_blk_init_pci(&sc->hal, &bars);
		if (rc != 0) {
			printf("evcore: virtio_blk_init_pci failed rc=%d\n", rc);
			goto fail;
		}
		cap = virtio_blk_capacity();
		bs = virtio_blk_block_size();
		feats = virtio_blk_features();
		printf("evcore: blk cap=%llu blksize=%u feats=0x%llx\n",
		    (unsigned long long)cap, bs, (unsigned long long)feats);
		memset(buf, 0, sizeof(buf));
		rn = virtio_blk_read(0, buf, 512);
		memset(buf, 0, sizeof(buf));
		memcpy(buf, msg, sizeof(msg));
		wn = virtio_blk_write(8, buf, 512);
		fl = virtio_blk_flush();
		memset(cmp, 0, sizeof(cmp));
		rn2 = virtio_blk_read(8, cmp, 512);
		printf("evcore: blk read0=%d write=%d flush=%d readback=%d data=%.24s\n",
		    rn, wn, fl, rn2, cmp);
		for (mi = 0; mi < sizeof(msg); mi++) {
			if (cmp[mi] != (uint8_t)msg[mi]) {
				match = 0;
				break;
			}
		}
		if (rn == 512 && wn == 512 && fl == 0 && rn2 == 512 && match)
			printf("evcore: BLK_TEST PASS\n");
		else
			printf("evcore: BLK_TEST FAIL\n");
		virtio_blk_shutdown();
		ev_unmap_bars(sc);
		if (sc->dmamap != NULL)
			bus_dmamap_destroy(sc->dmat, sc->dmamap);
		cv_destroy(&sc->cv);
		mutex_destroy(&sc->lock);
		sc->attached = 1;
		return;
	}

	rc = virtio_serial_init_pci(&sc->hal, &bars);
	if (rc != 0) {
		printf("virtio_serial_init_pci failed rc=%d\n", rc);
		goto fail;
	}
	printf("virtio-serial core initialised\n");

	for (i = 0; i < 2000; i++) {
		virtio_serial_poll();
		sc->port = virtio_serial_port();
		if (sc->port > 0)
			break;
		delay(1000);
	}
	printf("port=%d\n", sc->port);
	if (sc->port <= 0)
		goto fail;

	rc = virtio_rpc_init(&evcore_ops, (const uint8_t *)"netbsd",
	    (const uint8_t *)"fileos-netbsd-1");
	if (rc != 0) {
		printf("virtio_rpc_init failed rc=%d\n", rc);
		goto fail;
	}

	sc->stopped = 0;
	sc->attached = 1;
	if (kthread_create(PRI_NONE, 0, NULL, evcore_poll_thread, sc, &sc->lwp,
	    "evcore") != 0) {
		printf("kthread_create failed\n");
		sc->attached = 0;
		goto fail;
	}
	printf("RPC server running on virtio-serial port %d\n",
	    sc->port);
	return;

fail:
	ev_unmap_bars(sc);
	cv_destroy(&sc->cv);
	mutex_destroy(&sc->lock);
}


static struct evcore_softc evcore_sc;

static int
evcore_modcmd(modcmd_t cmd, void *opaque)
{
	static int found;
	struct pci_attach_args pa;

	switch (cmd) {
	case MODULE_CMD_INIT:
		{
			struct evcore_find_arg fa;
			uint16_t product = 0;

			memset(&pa, 0, sizeof(pa));
			fa.out = &pa;
			fa.product = PCI_PRODUCT_QUMRANET_VIRTIO_1040 + 2;
			if (pci_find_device1(&pa, evcore_find_pci, &fa) == 0) {
				fa.product = PCI_PRODUCT_QUMRANET_VIRTIO_1040 + 3;
				if (pci_find_device1(&pa, evcore_find_pci, &fa) == 0) {
					printf("evcore: no virtio-blk/serial PCI device\n");
					return (ENXIO);
				}
			}
			product = fa.product;
			(void)product;
		}
		found = 1;
		mutex_init(&evcore_dma_lock, MUTEX_DEFAULT, IPL_NONE);
		/* Disable MSI-X left enabled by the in-kernel virtio driver. */
		{
			int off;
			if (pci_get_capability(pa.pa_pc, pa.pa_tag,
			    PCI_CAP_MSIX, &off, NULL)) {
				pcireg_t ctl = pci_conf_read(pa.pa_pc, pa.pa_tag,
				    off + PCI_MSIX_CTL);
				ctl &= ~0x00008000;
				pci_conf_write(pa.pa_pc, pa.pa_tag,
				    off + PCI_MSIX_CTL, ctl);
			}
		}
		evcore_attach(&evcore_sc, &pa);
		return (0);
	case MODULE_CMD_FINI:
		if (!found)
			return (ENOENT);
		if (evcore_sc.attached) {
			mutex_enter(&evcore_sc.lock);
			evcore_sc.stopped = 1;
			cv_broadcast(&evcore_sc.cv);
			mutex_exit(&evcore_sc.lock);
			if (evcore_sc.lwp != NULL) {
				kthread_join(evcore_sc.lwp);
				evcore_sc.lwp = NULL;
			}
			evcore_sc.attached = 0;
			virtio_serial_shutdown();
			ev_unmap_bars(&evcore_sc);
			if (evcore_sc.dmamap != NULL)
				bus_dmamap_destroy(evcore_sc.dmat, evcore_sc.dmamap);
			cv_destroy(&evcore_sc.cv);
			mutex_destroy(&evcore_sc.lock);
		}
		mutex_destroy(&evcore_dma_lock);
		found = 0;
		return (0);
	default:
		return (ENOTTY);
	}
}

MODULE(MODULE_CLASS_MISC, evcore, NULL);
