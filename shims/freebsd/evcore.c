//
// FreeBSD kernel shim for the portable Rust virtio core (virtio-core, no_std staticlib).
//
// A self-contained kmod that implements the C `HalTable` (PCI config space, mapped BARs,
// contigmalloc DMA, nanouptime/DELAY) and drives a virtio-serial device (QEMU
// `virtio-serial-pci-non-transitional`, PCI 1af4:1043) with the Rust core, then serves the
// private EVRP RPC protocol over the named port using kernel VFS calls (kern_openat /
// kern_pread / kern_pwrite / kern_statat / kern_getdirentries / kern_close).
//
// This is the FreeBSD equivalent of the Linux initramfs shim: it replaces a userspace guest
// agent with the in-kernel virtio driver + RPC server.
//
// Build: see Makefile (needs the FreeBSD 15.2 source tree + kernel build dir for the matching
// GENERIC-derived config). Load with `kldload ./evcore.ko`.
//
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/kernel.h>
#include <sys/module.h>
#include <sys/malloc.h>
#include <sys/bus.h>
#include <sys/rman.h>
#include <sys/kthread.h>
#include <sys/time.h>
#include <sys/syscallsubr.h>
#include <sys/fcntl.h>
#include <sys/uio.h>
#include <sys/stat.h>
#include <sys/dirent.h>
#include <sys/proc.h>
#include <sys/ucred.h>

#include <machine/bus.h>
#include <machine/resource.h>
#include <vm/vm.h>
#include <vm/pmap.h>

#include <dev/pci/pcivar.h>
#include <dev/pci/pcireg.h>

#include "bus_if.h"
#include "device_if.h"
#include "pci_if.h"

/* ---- C ABI exported by libvirtio_core.a (Rust core, rust target x86_64-fbsd-kmod) ---- */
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

struct evcore_softc {
	device_t dev;
	struct resource *bars[EVCORE_BARS];
	void *bar_va[EVCORE_BARS];
	struct HalTable hal;
	int attached;
	int port;
	int blk_mode;
	struct proc *kproc;
};

static struct evcore_softc *evcore_sc;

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
	return (pci_read_config(sc->dev, off, len));
}

static void
h_pci_write_config(void *ctx, uint16_t off, uint8_t len, uint32_t v)
{
	struct evcore_softc *sc = ctx;
	pci_write_config(sc->dev, off, v, len);
}

static int
h_dma_alloc(void *ctx, size_t len, size_t align, struct DmaBuf *out)
{
	void *p;
	size_t sz;

	(void)ctx;
	if (len == 0)
		return (0);
	if (align < PAGE_SIZE)
		align = PAGE_SIZE;
	sz = round_page(len);
	p = contigmalloc(sz, M_DEVBUF, M_WAITOK | M_ZERO, 0, (vm_paddr_t)~0ul, align, 0);
	if (p == NULL)
		return (0);
	out->virt = p;
	out->dma = (uint64_t)pmap_kextract((vm_offset_t)p);
	out->len = len;
	return (1);
}

static void
h_dma_free(void *ctx, const struct DmaBuf *b)
{
	(void)ctx;
	if (b->virt != NULL)
		contigfree(b->virt, round_page(b->len), M_DEVBUF);
}

static void
h_dma_sync_for_device(void *ctx, const struct DmaBuf *b)
{
	(void)ctx;
	(void)b;
	__asm__ __volatile__("mfence" ::: "memory");
}

static void
h_dma_sync_for_cpu(void *ctx, const struct DmaBuf *b)
{
	(void)ctx;
	(void)b;
	__asm__ __volatile__("mfence" ::: "memory");
}

static uint64_t
h_now_us(void *ctx)
{
	struct timespec ts;

	(void)ctx;
	nanouptime(&ts);
	return ((uint64_t)ts.tv_sec * 1000000ULL + (uint64_t)ts.tv_nsec / 1000ULL);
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
	char buf[200];
	size_t n;

	(void)ctx;
	(void)level;
	n = len < sizeof(buf) - 1 ? len : sizeof(buf) - 1;
	memcpy(buf, msg, n);
	buf[n] = 0;
	printf("evcore: %s\n", buf);
}

/* ---- FileOpsTable implementation over kernel VFS ---- */

static int
ev_path(const uint8_t *p, size_t n, char *out, size_t cap)
{
	if (n == 0 || n >= cap)
		return (-EINVAL);
	memcpy(out, p, n);
	out[n] = 0;
	return (0);
}

static int32_t
ops_read_file(void *ctx, const uint8_t *path, size_t plen, uint64_t off,
    uint8_t *buf, size_t len)
{
	struct thread *td = curthread;
	char p[512];
	int error, fd;

	(void)ctx;
	if (ev_path(path, plen, p, sizeof(p)) < 0)
		return (-EINVAL);
	error = kern_openat(td, AT_FDCWD, p, UIO_SYSSPACE, O_RDONLY, 0);
	if (error != 0)
		return (-error);
	fd = td->td_retval[0];
	td->td_retval[0] = 0;
	{
		struct iovec iov;
		struct uio auio;

		iov.iov_base = buf;
		iov.iov_len = len;
		memset(&auio, 0, sizeof(auio));
		auio.uio_iov = &iov;
		auio.uio_iovcnt = 1;
		auio.uio_resid = len;
		auio.uio_segflg = UIO_SYSSPACE;
		auio.uio_rw = UIO_READ;
		auio.uio_td = td;
		error = kern_preadv(td, fd, &auio, (off_t)off);
		if (error != 0) {
			kern_close(td, fd);
			return (-error);
		}
		len -= auio.uio_resid;
	}
	kern_close(td, fd);
	return ((int32_t)len);
}

static int32_t
ops_write_file(void *ctx, const uint8_t *path, size_t plen, uint64_t off,
    const uint8_t *data, size_t len)
{
	struct thread *td = curthread;
	char p[512];
	int error, fd;

	(void)ctx;
	if (ev_path(path, plen, p, sizeof(p)) < 0)
		return (-EINVAL);
	error = kern_openat(td, AT_FDCWD, p, UIO_SYSSPACE, O_WRONLY | O_CREAT, 0644);
	if (error != 0)
		return (-error);
	fd = td->td_retval[0];
	td->td_retval[0] = 0;
	{
		struct iovec iov;
		struct uio auio;

		iov.iov_base = (void *)(uintptr_t)data;
		iov.iov_len = len;
		memset(&auio, 0, sizeof(auio));
		auio.uio_iov = &iov;
		auio.uio_iovcnt = 1;
		auio.uio_resid = len;
		auio.uio_segflg = UIO_SYSSPACE;
		auio.uio_rw = UIO_WRITE;
		auio.uio_td = td;
		error = kern_pwritev(td, fd, &auio, (off_t)off);
		if (error != 0) {
			kern_close(td, fd);
			return (-error);
		}
		len -= auio.uio_resid;
	}
	kern_close(td, fd);
	return ((int32_t)len);
}

static int32_t
ops_stat_file(void *ctx, const uint8_t *path, size_t plen, uint64_t *size,
    uint32_t *mode, uint64_t *mtime, uint8_t *is_dir, uint8_t *symlink)
{
	struct thread *td = curthread;
	char p[512];
	struct stat sb;
	int error;

	(void)ctx;
	if (ev_path(path, plen, p, sizeof(p)) < 0)
		return (-EINVAL);
	error = kern_statat(td, 0, AT_FDCWD, p, UIO_SYSSPACE, &sb);
	if (error != 0)
		return (-error);
	*size = (uint64_t)sb.st_size;
	*mode = (uint32_t)sb.st_mode;
	*mtime = (uint64_t)sb.st_mtime;
	*is_dir = S_ISDIR(sb.st_mode) ? 1 : 0;
	*symlink = S_ISLNK(sb.st_mode) ? 1 : 0;
	return (0);
}

static int32_t
ops_list_dir(void *ctx, const uint8_t *path, size_t plen, uint8_t *out, size_t cap)
{
	struct thread *td = curthread;
	char p[512];
	char *dbuf;
	size_t pos;
	uint32_t count;
	int error, fd;

	(void)ctx;
	if (ev_path(path, plen, p, sizeof(p)) < 0)
		return (-EINVAL);
	if (cap < 4)
		return (-EINVAL);
	error = kern_openat(td, AT_FDCWD, p, UIO_SYSSPACE, O_RDONLY | O_DIRECTORY, 0);
	if (error != 0)
		return (-error);
	fd = td->td_retval[0];
	dbuf = malloc(8192, M_TEMP, M_WAITOK | M_ZERO);
	pos = 4;
	count = 0;
	for (;;) {
		off_t base;
		ssize_t resid, got;
		char *q, *end;

		td->td_retval[0] = 0;
		error = kern_getdirentries(td, fd, dbuf, 8192, &base, &resid,
		    UIO_SYSSPACE);
		if (error != 0)
			break;
		got = td->td_retval[0];
		if (got <= 0)
			break;
		end = dbuf + got;
		for (q = dbuf; q + (int)offsetof(struct dirent, d_name) < end; ) {
			struct dirent *dp = (struct dirent *)q;
			size_t nl;
			uint32_t l;

			if (dp->d_reclen == 0)
				break;
			if (dp->d_reclen > (size_t)(end - q))
				break;
			if (dp->d_namlen >= sizeof(dp->d_name))
				dp->d_namlen = sizeof(dp->d_name) - 1;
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
			q += dp->d_reclen;
		}
		if (error != 0)
			break;
	}
	free(dbuf, M_TEMP);
	kern_close(td, fd);
	if (error != 0)
		return (-error);
	memcpy(out, &count, 4);
	return ((int32_t)pos);
}


static int32_t
ops_delete_file(void *ctx, const uint8_t *path, size_t plen, uint8_t recursive)
{
	struct thread *td = curthread;
	char p[512];
	int error;

	(void)ctx;
	(void)recursive;
	if (ev_path(path, plen, p, sizeof(p)) < 0)
		return (-EINVAL);
	error = kern_unlinkat(td, AT_FDCWD, p, UIO_SYSSPACE, 0);
	if (error == EPERM || error == EISDIR) {
		error = kern_rmdirat(td, AT_FDCWD, p, UIO_SYSSPACE);
	}
	return (error != 0 ? -error : 0);
}

static int32_t
ops_shutdown(void *ctx, uint8_t mode)
{
	(void)ctx;
	EVENTHANDLER_INVOKE(shutdown_pre_sync, 0);
	if (mode == 2)
		kern_reboot(RB_AUTOBOOT, 0);
	else if (mode == 1)
		kern_reboot(RB_HALT, 0);
	else
		kern_reboot(RB_POWEROFF, 0);
	return (0);
}

static struct FileOpsTable evcore_ops = {
	.ctx = NULL,
	.read_file = ops_read_file,
	.write_file = ops_write_file,
	.stat_file = ops_stat_file,
	.list_dir = ops_list_dir,
	.delete_file = ops_delete_file,
	.shutdown = ops_shutdown,
};

/* ---- worker thread ---- */

static void
evcore_thread(void *arg)
{
	struct evcore_softc *sc = arg;

	while (sc->attached) {
		virtio_serial_poll();
		virtio_rpc_poll();
		pause_sbt("evcore", SBT_1MS, 0, C_HARDCLOCK);
	}
	kproc_exit(0);
}

/* ---- PCI driver ---- */

static int
evcore_probe(device_t dev)
{
	uint16_t vid, did;

	vid = pci_get_vendor(dev);
	did = pci_get_device(dev);
	if (vid != 0x1af4)
		return (ENXIO);
	/* Modern non-transitional virtio-blk: 0x1040 + 2 = 0x1042; virtio-serial: 0x1043. */
	if (did != 0x1043 && did != 0x1042)
		return (ENXIO);
	if (did == 0x1042) {
		device_set_desc(dev, "easy-vm-virtio Rust core virtio-blk");
		return (BUS_PROBE_SPECIFIC);
	}
	device_set_desc(dev, "easy-vm-virtio Rust core virtio-serial");
	/*
	 * Beat the in-tree virtio_pci_modern driver (BUS_PROBE_DEFAULT): this module owns the
	 * device exclusively. evcore_modevent detaches the in-tree driver before registration.
	 */
	return (BUS_PROBE_SPECIFIC);
}

static int
evcore_map_bars(struct evcore_softc *sc)
{
	device_t dev = sc->dev;
	int i;

	for (i = 0; i < EVCORE_BARS; i++) {
		uint32_t v;
		uint64_t start;
		vm_size_t size;
		int rid, is64;

		v = pci_read_config(dev, PCIR_BAR(i), 4);
		if (v & 1) {
			/* I/O BAR: not used by virtio-pci modern. */
			continue;
		}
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
		start = rman_get_start(sc->bars[i]);
		size = rman_get_size(sc->bars[i]);
		sc->bar_va[i] = pmap_mapdev((vm_paddr_t)start, size);
		if (sc->bar_va[i] == NULL) {
			device_printf(dev, "cannot map BAR%d\n", i);
			return (ENOMEM);
		}
		device_printf(dev, "BAR%d at 0x%jx size 0x%jx -> %p\n", i,
		    (uintmax_t)start, (uintmax_t)size, sc->bar_va[i]);
		/*
		 * The upper half of a 64-bit BAR is part of the same resource; asking
		 * bus_alloc_resource_any for it would treat the high half of the BAR
		 * address as a separate BAR. Mirror the mapping and skip it.
		 */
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
			int is64 = ((pci_read_config(sc->dev, PCIR_BAR(i), 4) >> 1) & 3) == 2;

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
evcore_attach(device_t dev)
{
	struct evcore_softc *sc;
	struct BarMap bars;
	uint8_t *name = (uint8_t *)"freebsd";
	int error, i, rc;

	sc = device_get_softc(dev);
	sc->dev = dev;

	error = evcore_map_bars(sc);
	if (error != 0) {
		evcore_unmap_bars(sc);
		return (error);
	}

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

	if (pci_get_device(dev) == 0x1042) {
		uint64_t cap, feats;
		uint32_t bs;
		uint8_t buf[512];
		int32_t rn, wn, fl;
		static const char msg[] = "BLK-WRITE-TEST-FREEBSD";
		uint8_t cmp[512];

		rc = virtio_blk_init_pci(&sc->hal, &bars);
		if (rc != 0) {
			device_printf(dev, "virtio_blk_init_pci failed rc=%d\n", rc);
			evcore_unmap_bars(sc);
			return (ENXIO);
		}
		cap = virtio_blk_capacity();
		bs = virtio_blk_block_size();
		feats = virtio_blk_features();
		device_printf(dev, "blk cap=%ju blksize=%u feats=0x%jx\n",
		    (uintmax_t)cap, bs, (uintmax_t)feats);
		memset(buf, 0, sizeof(buf));
		rn = virtio_blk_read(0, buf, 512);
		memset(buf, 0x5a, sizeof(buf));
		memcpy(buf, msg, sizeof(msg));
		wn = virtio_blk_write(8, buf, 512);
		fl = virtio_blk_flush();
		memset(cmp, 0, sizeof(cmp));
		{
			int32_t rn2 = virtio_blk_read(8, cmp, 512);
			device_printf(dev, "blk read0=%d write=%d flush=%d readback=%d data=%.24s\n",
			    rn, wn, fl, rn2, cmp);
			if (rn == 512 && wn == 512 && fl == 0 && rn2 == 512 &&
			    memcmp(cmp, msg, sizeof(msg)) == 0)
				device_printf(dev, "BLK_TEST PASS\n");
			else
				device_printf(dev, "BLK_TEST FAIL\n");
		}
		virtio_blk_shutdown();
		evcore_unmap_bars(sc);
		sc->blk_mode = 1;
		return (0);
	}

	rc = virtio_serial_init_pci(&sc->hal, &bars);
	if (rc != 0) {
		device_printf(dev, "virtio_serial_init_pci failed rc=%d\n", rc);
		evcore_unmap_bars(sc);
		return (ENXIO);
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
	if (sc->port <= 0) {
		device_printf(dev, "no named port opened\n");
		return (ENXIO);
	}

	rc = virtio_rpc_init(&evcore_ops, name, (uint8_t *)"fileos-freebsd-1");
	if (rc != 0) {
		device_printf(dev, "virtio_rpc_init failed rc=%d\n", rc);
		return (ENXIO);
	}

	sc->attached = 1;
	evcore_sc = sc;
	/* 16 pages of kernel stack: the Rust core is not written for 16 KiB stacks. */
	error = kproc_create(evcore_thread, sc, &sc->kproc, 0, 16, "evcore");
	if (error != 0) {
		device_printf(dev, "kproc_create failed %d\n", error);
		sc->attached = 0;
		return (error);
	}
	device_printf(dev, "RPC server running on virtio-serial port %d\n", sc->port);
	return (0);
}

static int
evcore_detach(device_t dev)
{
	struct evcore_softc *sc = device_get_softc(dev);

	sc->attached = 0;
	if (sc->blk_mode) {
		evcore_sc = NULL;
		evcore_unmap_bars(sc);
		return (0);
	}
	if (sc->port > 0)
		virtio_serial_shutdown();
	evcore_sc = NULL;
	evcore_unmap_bars(sc);
	return (0);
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
	sizeof(struct evcore_softc),
};

static int
evcore_modevent(module_t mod, int what, void *arg)
{
	device_t dev;
	int error;

	(void)mod;
	(void)arg;
	switch (what) {
	case MOD_LOAD:
		/*
		 * The in-tree virtio_pci_modern driver may already own the function (its child
		 * device finds no console driver because EASYFSMOD has no virtio_console). Detach
		 * it so pci_driver_added() re-probes the function with our driver.
		 */
		dev = pci_find_device(0x1af4, 0x1043);
		if (dev != NULL && device_is_attached(dev)) {
			error = device_detach(dev);
			if (error != 0)
				printf("evcore: cannot detach in-tree virtio_pci: %d\n",
				    error);
		}
		dev = pci_find_device(0x1af4, 0x1042);
		if (dev != NULL && device_is_attached(dev)) {
			error = device_detach(dev);
			if (error != 0)
				printf("evcore: cannot detach in-tree virtio_pci(blk): %d\n",
				    error);
		}
		return (0);
	case MOD_QUIESCE:
		return (0);
	case MOD_UNLOAD:
		if (evcore_sc != NULL)
			return (EBUSY);
		return (0);
	default:
		return (EOPNOTSUPP);
	}
}

DRIVER_MODULE(evcore, pci, evcore_driver, evcore_modevent, NULL);
MODULE_VERSION(evcore, 1);
MODULE_DEPEND(evcore, pci, 1, 1, 1);
