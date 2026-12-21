/*
 * OpenBSD kernel shim for the portable Rust virtio core (virtio-core, no_std staticlib).
 *
 * OpenBSD has no loadable kernel module framework (no kmod), so this shim is compiled into
 * the EASYFSMOD_MP kernel as a normal `evcore* at pci?` driver (see Makefile and the
 * kernel config fragment). It implements the C `HalTable` using OpenBSD primitives:
 *   - PCI config space via pci_conf_read() / pci_conf_write()
 *   - BAR mapping via pci_mapreg_map() (with `_bus_space_map` fallback for 64-bit BARs)
 *   - DMA via bus_dma_tag_t from pci_attach_args + bus_dmamem_alloc/map/load
 *   - time via getmicrouptime() and DELAY()
 * and drives a virtio-serial PCI function (QEMU virtio-serial-pci-non-transitional,
 * 1af4:1043) with the Rust core, serving the private EVRP RPC protocol over the named port
 * using kernel VFS calls (NDINIT+vn_open / vn_rdwr / VOP_GETATTR / VOP_READDIR / vn_close).
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/device.h>
#include <sys/kernel.h>
#include <sys/malloc.h>
#include <sys/kthread.h>
#include <sys/proc.h>
#include <sys/time.h>
#include <sys/fcntl.h>
#include <sys/uio.h>
#include <sys/stat.h>
#include <sys/dirent.h>
#include <sys/vnode.h>
#include <sys/namei.h>
#include <sys/mount.h>
#include <sys/syslimits.h>
#include <sys/systm.h>
#include <sys/user.h>

#include <machine/bus.h>
#include <machine/cpu.h>

#include <dev/pci/pcireg.h>
#include <dev/pci/pcivar.h>
#include <dev/pci/pcidevs.h>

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

/* ---- device softc ---- */

#define EVCORE_BARS 6
#define EVCORE_DMA_SIZE (1024 * 1024)

struct evcore_softc {
	struct device sc_dev;
	struct pci_attach_args sc_pa;
	bus_space_tag_t bar_tag[EVCORE_BARS];
	bus_space_handle_t bar_h[EVCORE_BARS];
	bus_addr_t bar_base[EVCORE_BARS];
	bus_size_t bar_size[EVCORE_BARS];
	void *bar_va[EVCORE_BARS];

	/* One contiguous DMA region for all queues and buffers. */
	bus_dma_tag_t dmat;
	bus_dma_segment_t seg;
	int nsegs;
	void *dma_va;
	bus_addr_t dma_pa;
	size_t dma_len;
	size_t dma_off;
	bus_dmamap_t dmap;

	int attached;
	int stopped;
	int port;
	struct proc *kproc;

	struct HalTable hal;
};

/* ---- HAL implementation ---- */

static uint8_t
h_mmio_read8(void *ctx, size_t addr)
{
	(void)ctx;
	return (*(volatile uint8_t *)addr);
}

static void
h_mmio_write8(void *ctx, size_t addr, uint8_t v)
{
	(void)ctx;
	*(volatile uint8_t *)addr = v;
}

static uint16_t
h_mmio_read16(void *ctx, size_t addr)
{
	(void)ctx;
	return (*(volatile uint16_t *)addr);
}

static void
h_mmio_write16(void *ctx, size_t addr, uint16_t v)
{
	(void)ctx;
	*(volatile uint16_t *)addr = v;
}

static uint32_t
h_mmio_read32(void *ctx, size_t addr)
{
	(void)ctx;
	return (*(volatile uint32_t *)addr);
}

static void
h_mmio_write32(void *ctx, size_t addr, uint32_t v)
{
	(void)ctx;
	*(volatile uint32_t *)addr = v;
}

static uint32_t
h_pci_read_config(void *ctx, uint16_t off, uint8_t len)
{
	struct evcore_softc *sc = ctx;
	pcireg_t v;

	v = pci_conf_read(sc->sc_pa.pa_pc, sc->sc_pa.pa_tag, off & ~3);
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

	v = pci_conf_read(sc->sc_pa.pa_pc, sc->sc_pa.pa_tag, off & ~3);
	if (len == 1) {
		mask = 0xffu << ((off & 3) * 8);
		v = (v & ~mask) | ((val << ((off & 3) * 8)) & mask);
	} else if (len == 2) {
		mask = 0xffffu << ((off & 3) * 8);
		v = (v & ~mask) | ((val << ((off & 3) * 8)) & mask);
	} else {
		v = val;
	}
	pci_conf_write(sc->sc_pa.pa_pc, sc->sc_pa.pa_tag, off & ~3, v);
}

static int
h_dma_alloc(void *ctx, size_t len, size_t align, struct DmaBuf *out)
{
	struct evcore_softc *sc = ctx;
	size_t at, a;

	if (len == 0)
		return (0);
	if (align < 64)
		align = 64;
	a = (align + 63) & ~(size_t)63;
	at = (sc->dma_off + a - 1) & ~(a - 1);
	if (sc->dma_va == NULL || at + len > sc->dma_len)
		return (0);
	sc->dma_off = at + len;
	memset((char *)sc->dma_va + at, 0, len);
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
	(void)ctx;
	(void)b;
}

static void
h_dma_sync_for_cpu(void *ctx, const struct DmaBuf *b)
{
	(void)ctx;
	(void)b;
}

static uint64_t
h_now_us(void *ctx)
{
	struct timeval tv;

	(void)ctx;
	getmicrouptime(&tv);
	return ((uint64_t)tv.tv_sec * 1000000ULL + (uint64_t)tv.tv_usec);
}

static void
h_delay_us(void *ctx, uint32_t us)
{
	(void)ctx;
	DELAY(us);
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

/* ---- FileOpsTable over OpenBSD VFS ---- */

static int
ev_path(const uint8_t *p, size_t n, char *out, size_t cap)
{
	if (n == 0 || n >= cap)
		return (EINVAL);
	memcpy(out, p, n);
	out[n] = 0;
	return (0);
}

static int
ev_open(const char *path, int flags, int mode, struct proc *p, struct vnode **vpp)
{
	struct nameidata nd;
	int error;

	NDINIT(&nd, 0, 0, UIO_SYSSPACE, path, p);
	nd.ni_cnd.cn_flags |= KERNELPATH;
	error = vn_open(&nd, flags, mode);
	if (error != 0)
		return (error);
	*vpp = nd.ni_vp;
	VOP_UNLOCK(*vpp);
	return (0);
}

static int32_t
ops_read_file(void *ctx, const uint8_t *path, size_t plen, uint64_t off,
    uint8_t *buf, size_t len)
{
	struct vnode *vp = NULL;
	struct proc *p = curproc;
	char pbuf[512];
	size_t resid = 0;
	int error, ret;

	(void)ctx;
	KERNEL_LOCK();
	if (ev_path(path, plen, pbuf, sizeof(pbuf)) != 0) {
		ret = -EINVAL;
		goto out;
	}
	error = ev_open(pbuf, FREAD, 0, p, &vp);
	if (error != 0) {
		ret = -error;
		goto out;
	}
	error = vn_rdwr(UIO_READ, vp, (caddr_t)buf, (int)len, (off_t)off,
	    UIO_SYSSPACE, 0, p->p_ucred, &resid, p);
	(void)vn_close(vp, FREAD, p->p_ucred, p);
	ret = (error != 0) ? -error : (int32_t)(len - resid);
out:
	KERNEL_UNLOCK();
	return (ret);
}

static int32_t
ops_write_file(void *ctx, const uint8_t *path, size_t plen, uint64_t off,
    const uint8_t *data, size_t len)
{
	struct vnode *vp = NULL;
	struct proc *p = curproc;
	char pbuf[512];
	size_t resid = 0;
	int error, ret;

	(void)ctx;
	KERNEL_LOCK();
	if (ev_path(path, plen, pbuf, sizeof(pbuf)) != 0) {
		ret = -EINVAL;
		goto out;
	}
	error = ev_open(pbuf, FWRITE | O_CREAT, 0644, p, &vp);
	if (error != 0) {
		ret = -error;
		goto out;
	}
	error = vn_rdwr(UIO_WRITE, vp, (caddr_t)(uintptr_t)data, (int)len,
	    (off_t)off, UIO_SYSSPACE, IO_SYNC, p->p_ucred,
	    &resid, p);
	(void)vn_close(vp, FWRITE, p->p_ucred, p);
	ret = (error != 0) ? -error : (int32_t)(len - resid);
out:
	KERNEL_UNLOCK();
	return (ret);
}

static int32_t
ops_stat_file(void *ctx, const uint8_t *path, size_t plen, uint64_t *size,
    uint32_t *mode, uint64_t *mtime, uint8_t *is_dir, uint8_t *symlink)
{
	struct vnode *vp = NULL;
	struct proc *p = curproc;
	char pbuf[512];
	struct stat sb;
	int error, ret;

	(void)ctx;
	KERNEL_LOCK();
	if (ev_path(path, plen, pbuf, sizeof(pbuf)) != 0) {
		ret = -EINVAL;
		goto out;
	}
	error = ev_open(pbuf, FREAD, 0, p, &vp);
	if (error != 0) {
		ret = -error;
		goto out;
	}
	error = vn_stat(vp, &sb, p);
	(void)vn_close(vp, FREAD, p->p_ucred, p);
	if (error != 0) {
		ret = -error;
		goto out;
	}
	*size = (uint64_t)sb.st_size;
	*mode = (uint32_t)sb.st_mode;
	*mtime = (uint64_t)sb.st_mtime;
	*is_dir = S_ISDIR(sb.st_mode) ? 1 : 0;
	*symlink = S_ISLNK(sb.st_mode) ? 1 : 0;
	ret = 0;
out:
	KERNEL_UNLOCK();
	return (ret);
}

static int32_t
ops_list_dir(void *ctx, const uint8_t *path, size_t plen, uint8_t *out,
    size_t cap)
{
	struct vnode *vp = NULL;
	struct proc *p = curproc;
	struct uio auio;
	struct iovec aiov;
	char pbuf[512];
	char *dbuf = NULL;
	size_t pos;
	uint32_t count;
	int error, eofflag = 0, ret;

	(void)ctx;
	KERNEL_LOCK();
	if (ev_path(path, plen, pbuf, sizeof(pbuf)) != 0) {
		ret = -EINVAL;
		goto out;
	}
	if (cap < 4) {
		ret = -EINVAL;
		goto out;
	}
	error = ev_open(pbuf, FREAD | O_DIRECTORY, 0, p, &vp);
	if (error != 0) {
		ret = -error;
		goto out;
	}
	if (vp->v_type != VDIR) {
		(void)vn_close(vp, FREAD, p->p_ucred, p);
		ret = -ENOTDIR;
		goto out;
	}
	dbuf = malloc(8192, M_TEMP, M_WAITOK | M_ZERO);
	memset(&auio, 0, sizeof(auio));
	aiov.iov_base = dbuf;
	aiov.iov_len = 8192;
	auio.uio_iov = &aiov;
	auio.uio_iovcnt = 1;
	auio.uio_rw = UIO_READ;
	auio.uio_segflg = UIO_SYSSPACE;
	auio.uio_procp = p;
	auio.uio_resid = 8192;
	auio.uio_offset = 0;
	error = VOP_READDIR(vp, &auio, p->p_ucred, &eofflag);
	(void)vn_close(vp, FREAD, p->p_ucred, p);
	if (error != 0) {
		ret = -error;
		goto out;
	}
	pos = 4;
	count = 0;
	{
		char *q = dbuf;
		char *end = dbuf + (8192 - auio.uio_resid);
		while (q + (int)offsetof(struct dirent, d_name) < end) {
			struct dirent *dp = (struct dirent *)q;
			size_t nl;
			uint32_t l;

			if (dp->d_reclen < DIRENT_RECSIZE(1) ||
			    q + dp->d_reclen > end)
				break;
			dp->d_name[dp->d_namlen] = 0;
			nl = strlen(dp->d_name);
			if (strcmp(dp->d_name, ".") != 0 &&
			    strcmp(dp->d_name, "..") != 0 && nl > 0) {
				if (pos + 4 + nl > cap) {
					ret = -ENOMEM;
					goto out;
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
	memcpy(out, &count, 4);
	ret = (int32_t)pos;
out:
	if (dbuf != NULL)
		free(dbuf, M_TEMP, 8192);
	KERNEL_UNLOCK();
	return (ret);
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

	while (!sc->stopped) {
		virtio_serial_poll();
		(void)virtio_rpc_poll();
		tsleep_nsec(sc, PWAIT, "evcore", 1000000);
	}
	kthread_exit(0);
}

static void
evcore_start_thread(void *arg)
{
	struct evcore_softc *sc = arg;

	if (kthread_create(evcore_poll_thread, sc, &sc->kproc, "evcore") != 0) {
		printf("evcore: kthread_create failed\n");
		sc->attached = 0;
	}
}

/* ---- BAR mapping ---- */

static int
evcore_map_bars(struct evcore_softc *sc)
{
	struct pci_attach_args *pa = &sc->sc_pa;
	int i;

	for (i = 0; i < EVCORE_BARS; i++) {
		pcireg_t type, reg, addr_lo, addr_hi = 0;
		bus_addr_t base, size = 0;
		int is64;

		reg = PCI_MAPREG_START + i * 4;
		if (pci_mapreg_probe(pa->pa_pc, pa->pa_tag, reg, &type) == 0)
			continue;
		if (PCI_MAPREG_TYPE(type) == PCI_MAPREG_TYPE_IO)
			continue;
		is64 = (type & 0x4) != 0;
		addr_lo = pci_conf_read(pa->pa_pc, pa->pa_tag, reg);
		base = addr_lo & ~(pcireg_t)0xf;
		if (is64) {
			addr_hi = pci_conf_read(pa->pa_pc, pa->pa_tag, reg + 4);
			base |= (bus_addr_t)addr_hi << 32;
		}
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
		sc->bar_tag[i] = pa->pa_memt;
		if (_bus_space_map(pa->pa_memt, base, size, 0,
		    &sc->bar_h[i]) != 0) {
			printf("evcore: cannot map BAR%d base=0x%lx size=0x%lx\n",
			    i, (unsigned long)base, (unsigned long)size);
			return (EIO);
		}
		sc->bar_base[i] = base;
		sc->bar_size[i] = size;
		sc->bar_va[i] = (void *)sc->bar_h[i];
		printf("evcore: BAR%d base=0x%lx size=0x%lx va=%p\n", i,
		    (unsigned long)base, (unsigned long)size, sc->bar_va[i]);
		if (is64 && i + 1 < EVCORE_BARS) {
			sc->bar_va[i + 1] = sc->bar_va[i];
			sc->bar_h[i + 1] = sc->bar_h[i];
			sc->bar_size[i + 1] = 0;	/* same as previous */
			i++;
		}
	}
	return (0);
}

static int
evcore_alloc_dma(struct evcore_softc *sc)
{
	struct pci_attach_args *pa = &sc->sc_pa;
	int error;

	sc->dmat = pa->pa_dmat;
	error = bus_dmamem_alloc(sc->dmat, EVCORE_DMA_SIZE, PAGE_SIZE, 0,
	    &sc->seg, 1, &sc->nsegs, BUS_DMA_WAITOK | BUS_DMA_ZERO);
	if (error != 0) {
		printf("evcore: bus_dmamem_alloc failed %d\n", error);
		return (ENOMEM);
	}
	error = bus_dmamem_map(sc->dmat, &sc->seg, 1, EVCORE_DMA_SIZE,
	    (caddr_t *)&sc->dma_va, BUS_DMA_WAITOK);
	if (error != 0) {
		printf("evcore: bus_dmamem_map failed %d\n", error);
		return (ENOMEM);
	}
	error = bus_dmamap_create(sc->dmat, EVCORE_DMA_SIZE, 1, EVCORE_DMA_SIZE,
	    0, BUS_DMA_WAITOK, &sc->dmap);
	if (error != 0) {
		printf("evcore: bus_dmamap_create failed %d\n", error);
		return (ENOMEM);
	}
	error = bus_dmamap_load(sc->dmat, sc->dmap, sc->dma_va, EVCORE_DMA_SIZE,
	    NULL, BUS_DMA_WAITOK);
	if (error != 0) {
		printf("evcore: bus_dmamap_load failed %d\n", error);
		return (error);
	}
	sc->dma_pa = sc->seg.ds_addr;
	sc->dma_len = EVCORE_DMA_SIZE;
	sc->dma_off = 0;
	printf("evcore: DMA va=%p pa=0x%lx len=%zu\n", sc->dma_va,
	    (unsigned long)sc->dma_pa, sc->dma_len);
	return (0);
}

/* ---- PCI driver ---- */

static int
evcore_match(struct device *parent, void *match, void *aux)
{
	struct pci_attach_args *pa = aux;

	if (PCI_VENDOR(pa->pa_id) != PCI_VENDOR_QUMRANET)
		return (0);
	if (PCI_PRODUCT(pa->pa_id) != 0x1043 &&
	    PCI_PRODUCT(pa->pa_id) != 0x1042)
		return (0);
	/* Beat the generic virtio_pci / vioblk drivers (return 1) for our functions. */
	return (2);
}

static void
evcore_attach(struct device *parent, struct device *self, void *aux)
{
	struct evcore_softc *sc = (struct evcore_softc *)self;
	struct pci_attach_args *pa = aux;
	struct BarMap bars;
	int i, rc;

	sc->sc_pa = *pa;
	sc->dmat = pa->pa_dmat;
	printf("vendor=%x device=%x\n", PCI_VENDOR(pa->pa_id),
	    PCI_PRODUCT(pa->pa_id));

	if (evcore_map_bars(sc) != 0)
		goto fail;
	if (evcore_alloc_dma(sc) != 0)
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
		bars.bases[i] = (size_t)sc->bar_va[i];

	if (PCI_PRODUCT(pa->pa_id) == 0x1042) {
		uint64_t cap, feats;
		uint32_t bs;
		uint8_t buf[512], cmp[512];
		int32_t rn, wn, fl, rn2;
		size_t mi;
		int match = 1;
		static const char msg[] = "BLK-WRITE-TEST-OPENBSD";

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
		return;
	}

	rc = virtio_serial_init_pci(&sc->hal, &bars);
	if (rc != 0) {
		printf("evcore: virtio_serial_init_pci failed rc=%d\n", rc);
		goto fail;
	}
	printf("evcore: virtio-serial core initialised\n");

	for (i = 0; i < 2000; i++) {
		virtio_serial_poll();
		sc->port = virtio_serial_port();
		if (sc->port > 0)
			break;
		DELAY(1000);
	}
	printf("evcore: port=%d\n", sc->port);
	if (sc->port <= 0)
		goto fail;

	rc = virtio_rpc_init(&evcore_ops, (const uint8_t *)"openbsd",
	    (const uint8_t *)"fileos-openbsd-1");
	if (rc != 0) {
		printf("evcore: virtio_rpc_init failed rc=%d\n", rc);
		goto fail;
	}

	sc->stopped = 0;
	sc->attached = 1;
	/* Creating a kthread during autoconf is unsafe; defer until autoconf finishes. */
	kthread_create_deferred(evcore_start_thread, sc);
	printf("evcore: RPC server running on virtio-serial port %d\n",
	    sc->port);
	return;

fail:
	printf("evcore: attach failed\n");
}

const struct cfattach evcore_ca = {
	sizeof(struct evcore_softc),
	evcore_match,
	evcore_attach,
	NULL,
	NULL
};

struct cfdriver evcore_cd = {
	NULL, "evcore", DV_DULL
};
