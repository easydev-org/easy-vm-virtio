/*
 * DragonFly BSD kernel shim for the portable Rust virtio core (virtio-core, no_std staticlib).
 *
 * A loadable driver module (`evcore.ko`) that implements the C `HalTable` using DragonFly
 * primitives:
 *   - PCI config space via pci_read_config() / pci_write_config()
 *   - BAR mapping via bus_alloc_resource_any(RF_ACTIVE) + rman_get_virtual()
 *   - DMA via bus_dmamem_coherent_any() + bump allocator
 *   - time via getmicrouptime() and DELAY()
 * and drives a virtio-serial PCI function (QEMU virtio-serial-pci-non-transitional,
 * 1af4:1043) with the Rust core, serving the private EVRP RPC protocol over the named port
 * using kernel VFS calls (fp_open / fp_pread / fp_pwrite / fp_stat / VOP_READDIR / fp_close).
 *
 * DragonFly's built-in virtio_pci only matches device IDs 0x1000..0x103F, so 0x1043 is free
 * for this driver (DRIVER_MODULE on pci).
 *
 * Build: see Makefile (inside the DragonFly builder VM with KERNBUILDDIR pointing at the
 * EASYFSMOD64 kernel build directory). Load with `kldload ./evcore.ko`.
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/kernel.h>
#include <sys/module.h>
#include <sys/malloc.h>
#include <sys/bus.h>
#include <sys/bus_dma.h>
#include <sys/rman.h>
#include <sys/kthread.h>
#include <sys/time.h>
#include <sys/file.h>
#include <sys/file2.h>
#include <sys/fcntl.h>
#include <sys/uio.h>
#include <sys/stat.h>
#include <sys/dirent.h>
#include <sys/vnode.h>
#include <sys/vfsops.h>
#include <sys/nlookup.h>
#include <sys/proc.h>
#include <sys/thread.h>
#include <sys/thread2.h>
#include <sys/ucred.h>
#include <sys/mount.h>


#include <bus/pci/pcivar.h>
#include <bus/pci/pcireg.h>

#include "bus_if.h"
#include "device_if.h"
#include "pci_if.h"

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
	device_t dev;
	struct resource *bars[EVCORE_BARS];
	void *bar_va[EVCORE_BARS];

	/* One contiguous DMA region for all queues and buffers. */
	bus_dma_tag_t dmat;
	bus_dmamap_t dmap;
	void *dma_va;
	bus_addr_t dma_pa;
	size_t dma_len;
	size_t dma_off;

	int attached;
	int stopped;
	int port;
	thread_t td;
	/* simple serialisation of the single poll thread vs detach */
	struct spinlock lock;
	struct lwkt_serialize slz;

	struct HalTable hal;
};

static struct evcore_softc evcore_sc;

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

	if (len == 1)
		return (pci_read_config(sc->dev, off, 1));
	if (len == 2)
		return (pci_read_config(sc->dev, off, 2));
	return (pci_read_config(sc->dev, off, 4));
}

static void
h_pci_write_config(void *ctx, uint16_t off, uint8_t len, uint32_t val)
{
	struct evcore_softc *sc = ctx;

	if (len == 1)
		pci_write_config(sc->dev, off, val, 1);
	else if (len == 2)
		pci_write_config(sc->dev, off, val, 2);
	else
		pci_write_config(sc->dev, off, val, 4);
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
	kprintf("evcore: %s\n", buf);
}

/* ---- FileOpsTable over DragonFly VFS ---- */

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
	struct file *fp = NULL;
	char p[512];
	ssize_t res = 0;
	int error;

	(void)ctx;
	if (ev_path(path, plen, p, sizeof(p)) != 0)
		return (-EINVAL);
	error = fp_open(p, O_RDONLY, 0, &fp);
	if (error != 0)
		return (-error);
	error = fp_pread(fp, buf, len, (off_t)off, &res, UIO_SYSSPACE);
	fp_close(fp);
	if (error != 0)
		return (-error);
	return ((int32_t)res);
}

static int32_t
ops_write_file(void *ctx, const uint8_t *path, size_t plen, uint64_t off,
    const uint8_t *data, size_t len)
{
	struct file *fp = NULL;
	char p[512];
	ssize_t res = 0;
	int error;

	(void)ctx;
	if (ev_path(path, plen, p, sizeof(p)) != 0)
		return (-EINVAL);
	error = fp_open(p, O_WRONLY | O_CREAT, 0644, &fp);
	if (error != 0)
		return (-error);
	error = fp_pwrite(fp, (void *)(uintptr_t)data, len, (off_t)off, &res,
	    UIO_SYSSPACE);
	fp_close(fp);
	if (error != 0)
		return (-error);
	return ((int32_t)res);
}

static int32_t
ops_stat_file(void *ctx, const uint8_t *path, size_t plen, uint64_t *size,
    uint32_t *mode, uint64_t *mtime, uint8_t *is_dir, uint8_t *symlink)
{
	struct file *fp = NULL;
	struct stat st;
	char p[512];
	int error;

	(void)ctx;
	if (ev_path(path, plen, p, sizeof(p)) != 0)
		return (-EINVAL);
	error = fp_open(p, O_RDONLY, 0, &fp);
	if (error != 0)
		return (-error);
	memset(&st, 0, sizeof(st));
	error = fp_stat(fp, &st);
	fp_close(fp);
	if (error != 0)
		return (-error);
	*size = (uint64_t)st.st_size;
	*mode = (uint32_t)st.st_mode;
	*mtime = (uint64_t)st.st_mtime;
	*is_dir = S_ISDIR(st.st_mode) ? 1 : 0;
	*symlink = S_ISLNK(st.st_mode) ? 1 : 0;
	return (0);
}

static int32_t
ops_list_dir(void *ctx, const uint8_t *path, size_t plen, uint8_t *out,
    size_t cap)
{
	struct file *fp = NULL;
	struct vnode *vp;
	struct iovec iov;
	struct uio auio;
	char p[512];
	char *dbuf;
	size_t pos;
	uint32_t count;
	int error, eofflag = 0;

	(void)ctx;
	if (ev_path(path, plen, p, sizeof(p)) != 0)
		return (-EINVAL);
	if (cap < 4)
		return (-EINVAL);
	error = fp_open(p, O_RDONLY, 0, &fp);
	if (error != 0)
		return (-error);
	vp = (struct vnode *)fp->f_data;
	if (vp->v_type != VDIR) {
		fp_close(fp);
		return (-ENOTDIR);
	}
	dbuf = kmalloc(8192, M_TEMP, M_WAITOK | M_ZERO);
	memset(&auio, 0, sizeof(auio));
	iov.iov_base = dbuf;
	iov.iov_len = 8192;
	auio.uio_iov = &iov;
	auio.uio_iovcnt = 1;
	auio.uio_rw = UIO_READ;
	auio.uio_segflg = UIO_SYSSPACE;
	auio.uio_td = curthread;
	auio.uio_resid = 8192;
	auio.uio_offset = fp->f_offset;
	error = VOP_READDIR_FP(vp, &auio, fp->f_cred, &eofflag, NULL, NULL, fp);
	fp->f_offset = auio.uio_offset;
	fp_close(fp);
	if (error != 0) {
		kfree(dbuf, M_TEMP);
		return (-error);
	}
	pos = 4;
	count = 0;
	{
		char *q = dbuf;
		char *end = dbuf + (8192 - auio.uio_resid);
		while (q + offsetof(struct dirent, d_name) < end) {
			struct dirent *dp = (struct dirent *)q;
			size_t nl;
			uint32_t l;

			if (dp->d_namlen >= sizeof(dp->d_name))
				break;
			if (q + _DIRENT_DIRSIZ(dp) > end)
				break;
			dp->d_name[dp->d_namlen] = 0;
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
			q += _DIRENT_DIRSIZ(dp);
		}
	}
	kfree(dbuf, M_TEMP);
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

	while (!sc->stopped) {
		virtio_serial_poll();
		(void)virtio_rpc_poll();
		tsleep(sc, 0, "evcore", 1);
	}
	kthread_exit();
}

/* ---- PCI driver ---- */

static int
evcore_probe(device_t dev)
{
	if (pci_get_vendor(dev) != 0x1af4)
		return (ENXIO);
	if (pci_get_device(dev) != 0x1043 && pci_get_device(dev) != 0x1042)
		return (ENXIO);
	if (pci_get_device(dev) == 0x1042)
		device_set_desc(dev, "easy-vm-virtio Rust core virtio-blk");
	else
		device_set_desc(dev, "easy-vm-virtio Rust core virtio-serial");
	return (BUS_PROBE_DEFAULT);
}

static int
evcore_map_bars(struct evcore_softc *sc)
{
	device_t dev = sc->dev;
	int i;

	for (i = 0; i < EVCORE_BARS; i++) {
		uint32_t v;
		int rid, is64;

		v = pci_read_config(dev, PCIR_BAR(i), 4);
		if (v & 1)
			continue;	/* I/O BAR */
		if (v == 0 || v == 0xffffffff)
			continue;
		is64 = ((v >> 1) & 3) == 2;
		rid = PCIR_BAR(i);
		sc->bars[i] = bus_alloc_resource_any(dev, SYS_RES_MEMORY, &rid,
		    RF_ACTIVE);
		if (sc->bars[i] == NULL) {
			device_printf(dev, "cannot allocate BAR%d\n", i);
			return (ENXIO);
		}
		sc->bar_va[i] = (void *)rman_get_virtual(sc->bars[i]);
		device_printf(dev, "BAR%d at 0x%jx size 0x%jx -> %p\n", i,
		    (uintmax_t)rman_get_start(sc->bars[i]),
		    (uintmax_t)rman_get_size(sc->bars[i]), sc->bar_va[i]);
		if (is64 && i + 1 < EVCORE_BARS) {
			sc->bar_va[i + 1] = sc->bar_va[i];
			i++;
		}
	}
	return (0);
}

static void
evcore_unmap_bars(struct evcore_softc *sc)
{
	int i;

	for (i = 0; i < EVCORE_BARS; i++) {
		if (sc->bars[i] != NULL) {
			int rid = PCIR_BAR(i);
			int is64 = ((pci_read_config(sc->dev, PCIR_BAR(i), 4) >> 1)
			    & 3) == 2;

			bus_release_resource(sc->dev, SYS_RES_MEMORY, rid,
			    sc->bars[i]);
			sc->bars[i] = NULL;
			sc->bar_va[i] = NULL;
			if (is64 && i + 1 < EVCORE_BARS) {
				i++;
				sc->bars[i] = NULL;
				sc->bar_va[i] = NULL;
			}
		}
	}
}

static int
evcore_alloc_dma(struct evcore_softc *sc)
{
	sc->dma_va = bus_dmamem_coherent_any(NULL, PAGE_SIZE, EVCORE_DMA_SIZE,
	    BUS_DMA_WAITOK | BUS_DMA_ZERO, &sc->dmat, &sc->dmap, &sc->dma_pa);
	if (sc->dma_va == NULL) {
		device_printf(sc->dev, "bus_dmamem_coherent_any failed\n");
		return (ENOMEM);
	}
	sc->dma_len = EVCORE_DMA_SIZE;
	sc->dma_off = 0;
	device_printf(sc->dev, "DMA va=%p pa=0x%jx\n", sc->dma_va,
	    (uintmax_t)sc->dma_pa);
	return (0);
}

static int
evcore_attach(device_t dev)
{
	struct evcore_softc *sc = &evcore_sc;
	struct BarMap bars;
	int i, rc;

	device_printf(dev, "vendor=%x device=%x\n", pci_get_vendor(dev),
	    pci_get_device(dev));
	memset(sc, 0, sizeof(*sc));
	sc->dev = dev;
	pci_enable_busmaster(dev);

	if (evcore_map_bars(sc) != 0)
		goto fail;
	if (evcore_alloc_dma(sc) != 0)
		goto fail;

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

	if (pci_get_device(dev) == 0x1042) {
		uint64_t cap, feats;
		uint32_t bs;
		uint8_t buf[512], cmp[512];
		int32_t rn, wn, fl, rn2;
		size_t mi;
		int match = 1;
		static const char msg[] = "BLK-WRITE-TEST-DRAGONFLY";

		rc = virtio_blk_init_pci(&sc->hal, &bars);
		if (rc != 0) {
			device_printf(dev, "virtio_blk_init_pci failed rc=%d\n", rc);
			goto fail;
		}
		cap = virtio_blk_capacity();
		bs = virtio_blk_block_size();
		feats = virtio_blk_features();
		device_printf(dev, "blk cap=%llu blksize=%u feats=0x%llx\n",
		    (unsigned long long)cap, bs, (unsigned long long)feats);
		memset(buf, 0, sizeof(buf));
		rn = virtio_blk_read(0, buf, 512);
		memset(buf, 0, sizeof(buf));
		memcpy(buf, msg, sizeof(msg));
		wn = virtio_blk_write(8, buf, 512);
		fl = virtio_blk_flush();
		memset(cmp, 0, sizeof(cmp));
		rn2 = virtio_blk_read(8, cmp, 512);
		device_printf(dev, "blk read0=%d write=%d flush=%d readback=%d data=%.24s\n",
		    rn, wn, fl, rn2, cmp);
		for (mi = 0; mi < sizeof(msg); mi++) {
			if (cmp[mi] != (uint8_t)msg[mi]) {
				match = 0;
				break;
			}
		}
		if (rn == 512 && wn == 512 && fl == 0 && rn2 == 512 && match)
			device_printf(dev, "BLK_TEST PASS\n");
		else
			device_printf(dev, "BLK_TEST FAIL\n");
		virtio_blk_shutdown();
		sc->attached = 1;
		return (0);
	}

	rc = virtio_serial_init_pci(&sc->hal, &bars);
	if (rc != 0) {
		device_printf(dev, "virtio_serial_init_pci failed rc=%d\n", rc);
		goto fail;
	}
	device_printf(dev, "virtio-serial core initialised\n");

	for (i = 0; i < 2000; i++) {
		virtio_serial_poll();
		sc->port = virtio_serial_port();
		if (sc->port > 0)
			break;
		DELAY(1000);
	}
	device_printf(dev, "port=%d\n", sc->port);
	if (sc->port <= 0)
		goto fail;

	rc = virtio_rpc_init(&evcore_ops, (const uint8_t *)"dragonfly",
	    (const uint8_t *)"fileos-dragonfly-1");
	if (rc != 0) {
		device_printf(dev, "virtio_rpc_init failed rc=%d\n", rc);
		goto fail;
	}

	sc->stopped = 0;
	sc->attached = 1;
	if (kthread_create(evcore_poll_thread, sc, &sc->td, "evcore") != 0) {
		device_printf(dev, "kthread_create failed\n");
		sc->attached = 0;
		goto fail;
	}
	device_printf(dev, "RPC server running on virtio-serial port %d\n",
	    sc->port);
	return (0);

fail:
	evcore_unmap_bars(sc);
	return (ENXIO);
}

static int
evcore_detach(device_t dev)
{
	struct evcore_softc *sc = &evcore_sc;

	(void)dev;
	if (!sc->attached)
		return (0);
	sc->stopped = 1;
	wakeup(sc);
	sc->attached = 0;
	sc->port = 0;
	virtio_serial_shutdown();
	evcore_unmap_bars(sc);
	if (sc->dma_va != NULL) {
		bus_dmamem_free(sc->dmat, sc->dma_va, sc->dmap);
		bus_dma_tag_destroy(sc->dmat);
		sc->dma_va = NULL;
	}
	return (0);
}

static int
evcore_modevent(module_t mod, int type, void *data)
{
	(void)mod;
	(void)data;
	switch (type) {
	case MOD_LOAD:
	case MOD_UNLOAD:
	case MOD_SHUTDOWN:
		return (0);
	default:
		return (EOPNOTSUPP);
	}
}

static device_method_t evcore_methods[] = {
	DEVMETHOD(device_probe, evcore_probe),
	DEVMETHOD(device_attach, evcore_attach),
	DEVMETHOD(device_detach, evcore_detach),
	DEVMETHOD_END
};

static driver_t evcore_driver = {
	"evcore",
	evcore_methods,
	sizeof(struct evcore_softc)
};

static devclass_t evcore_devclass;

DRIVER_MODULE(evcore, pci, evcore_driver, evcore_devclass, evcore_modevent, NULL);
MODULE_VERSION(evcore, 1);
MODULE_DEPEND(evcore, pci, 1, 1, 1);
