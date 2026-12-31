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
#include <sys/reboot.h>
#include <sys/eventhandler.h>
#include <sys/fcntl.h>
#include <sys/uio.h>
#include <sys/stat.h>
#include <sys/dirent.h>
#include <sys/proc.h>
#include <sys/ucred.h>
#include <sys/imgact.h>
#include <sys/wait.h>
#include <sys/unistd.h>
#include <sys/filedesc.h>
#include <sys/sched.h>
#include <sys/bio.h>
#include <sys/disk.h>
#include <sys/mbuf.h>
#include <sys/epoch.h>
#include <sys/sockio.h>
#include <sys/lock.h>
#include <sys/mutex.h>
#include <sys/vnode.h>
#include <sys/random.h>
#include <dev/random/randomdev.h>
#include <dev/evdev/evdev.h>
#include <dev/evdev/input.h>
#include <dev/sound/pcm/sound.h>
#include <geom/geom_disk.h>
#include <net/if.h>
#include <net/if_types.h>
#include <net/if_var.h>
#include <net/ethernet.h>
#include <net/vnet.h>

#include <machine/bus.h>
#include <machine/resource.h>
#include <vm/vm.h>
#include <vm/vm_page.h>
#include <vm/pmap.h>

#include <dev/pci/pcivar.h>
#include <dev/pci/pcireg.h>

#include "bus_if.h"
#include "device_if.h"
#include "pci_if.h"

#include "evcore_abi.h"

/* ABI structs and externs come from evcore_abi.h. */

/* ---- device softc ---- */

#define EVCORE_BARS 6

struct evcore_snd_softc;
#define EVIO_BLK_MAX_VOLS 8
#define EVIO_NET_MAX_PORTS 8

struct evio_blk_vol {
	struct evcore_softc *sc;
	uint32_t id;
	uint64_t sectors;
	int read_only;
	struct disk *disk;
};

struct evio_net_port {
	struct evcore_softc *sc;
	uint32_t id;
	uint8_t mac[6];
	if_t ifp;
	int running;
};

/* Phase I: GPU dirty-rect tracking. The virtio-gpu framebuffer is scanned in 16-row
 * bands; only bands whose content changed since the last flush are sent with
 * virtio_gpu_flush_rect, coalescing adjacent dirty bands into one rect. */
#define EVIO_GPU_BAND_H 16

struct evio_gpu_state {
	struct evcore_softc *sc;
	struct proc *kproc;
	volatile int stop;
	volatile int done;
	int running;
	uint32_t width, height, stride, band_count;
	uint64_t *band_hash;
	uint8_t *band_dirty;
	struct mtx mtx;
	uint32_t flushes;
	uint32_t dirty_bands;
};

struct evcore_softc {
	device_t dev;
	struct resource *bars[EVCORE_BARS];
	void *bar_va[EVCORE_BARS];
	struct HalTable hal;
	int attached;
	int port;
	int blk_mode;
	int rng_mode;
	int balloon_mode;
	int net_mode;
	int input_mode;
	int32_t input_inst;
	int gpu_mode;
	struct evio_gpu_state gpu;
	int snd_mode;
	struct evcore_snd_softc *snd_sc;
	int evio_mode;
	int evio_evrp;
	struct proc *evio_kproc;
	struct proc *kproc;
	/* Real block device (GEOM g_disk) */
	struct disk *blk_disk;
	struct evio_blk_vol *blk_vols[EVIO_BLK_MAX_VOLS];
	int blk_inst;
	struct mtx blk_mtx;
	/* Real network interface (ifnet) */
	if_t net_if;
	struct evio_net_port *net_ports[EVIO_NET_MAX_PORTS];
	struct proc *net_kproc;
	volatile int net_stop;
	volatile int net_thread_done;
	int net_inst;
	struct mtx net_mtx;
	struct random_source rng_src;
	struct evdev_dev *evdev;
	volatile int input_stop;
	struct proc *input_kproc;
	/* Native virtio-balloon: a kproc follows config num_pages, allocating
	 * kernel pages for inflated PFNs and freeing them on deflate. */
#define EVBALLOON_MAX_PAGES 8192
	vm_page_t balloon_pages[EVBALLOON_MAX_PAGES];
	int balloon_npages;
	struct proc *balloon_kproc;
	volatile int balloon_stop;
};

/* ---- native virtio-snd -> FreeBSD sound(4) PCM ---- */

struct evcore_snd_softc;

struct evsnd_chan {
	struct evcore_snd_softc *ssc;
	struct pcm_channel *chan;
	struct snd_dbuf *buf;
	struct pcmchan_caps *caps;
	uint32_t ptr;
	int dir;
	int run;
};

struct evcore_snd_softc {
	struct snddev_info info;
	struct evcore_softc *parent;
	struct evsnd_chan chan;
	uint32_t cap_fmts[2];
	struct pcmchan_caps caps;
	struct callout callout;
	struct mtx lock;
	uint8_t *tmp;
	int stream_id;
	int stopped;
};

static struct evcore_snd_softc *evsnd_sc;

static int
evsnd_rate_code(uint32_t rate)
{
	switch (rate) {
	case 8000: return (1);
	case 11025: return (2);
	case 16000: return (3);
	case 22050: return (4);
	case 32000: return (5);
	case 44100: return (6);
	case 48000: return (7);
	case 96000: return (10);
	default: return (7);
	}
}

static int
evsnd_chan_free(kobj_t obj, void *data)
{
	struct evsnd_chan *ch = data;
	uint8_t *buf;

	(void)obj;
	buf = ch->buf->buf;
	free(buf, M_DEVBUF);
	return (0);
}

static void *
evsnd_chan_init(kobj_t obj, void *devinfo, struct snd_dbuf *b,
    struct pcm_channel *c, int dir)
{
	struct evcore_snd_softc *ssc = devinfo;
	struct evsnd_chan *ch = &ssc->chan;
	uint8_t *buf;
	size_t bufsz;

	(void)obj;
	mtx_lock(&ssc->lock);
	ch->ssc = ssc;
	ch->dir = dir;
	ch->chan = c;
	ch->buf = b;
	ch->caps = &ssc->caps;
	mtx_unlock(&ssc->lock);

	bufsz = pcm_getbuffersize(ssc->parent->dev, 2048, 4096, 65536);
	buf = malloc(bufsz, M_DEVBUF, M_WAITOK | M_ZERO);
	if (sndbuf_setup(b, buf, bufsz) != 0) {
		free(buf, M_DEVBUF);
		return (NULL);
	}
	return (ch);
}

static int
evsnd_chan_setformat(kobj_t obj, void *data, uint32_t format)
{
	struct evsnd_chan *ch = data;
	int i;

	(void)obj;
	for (i = 0; ch->caps->fmtlist[i]; i++)
		if (format == ch->caps->fmtlist[i])
			return (0);
	return (EINVAL);
}

static uint32_t
evsnd_chan_setspeed(kobj_t obj, void *data, uint32_t speed)
{
	struct evsnd_chan *ch = data;

	(void)obj;
	RANGE(speed, ch->caps->minspeed, ch->caps->maxspeed);
	return (speed);
}

static uint32_t
evsnd_chan_setblocksize(kobj_t obj, void *data, uint32_t blocksize)
{
	struct evsnd_chan *ch = data;

	(void)obj; (void)blocksize;
	return (ch->buf->blksz);
}

static void
evsnd_chan_io(void *arg)
{
	struct evcore_snd_softc *ssc = arg;
	struct evsnd_chan *ch = &ssc->chan;

	if (ssc->stopped || !ch->run)
		return;
	if (ch->buf != NULL && sndbuf_getready(ch->buf) >= 4) {
		uint32_t ready = sndbuf_getready(ch->buf);
		uint32_t n = min(ready, ch->buf->blksz);
		uint32_t align = ch->buf->align ? ch->buf->align : 4;
		n -= n % align;
		if (n > 0 && n <= 32768) {
			memcpy(ssc->tmp, sndbuf_getbufofs(ch->buf,
			    sndbuf_getreadyptr(ch->buf)), n);
			mtx_unlock(&ssc->lock);
			(void)virtio_snd_pcm_write_inst(0, ssc->stream_id, ssc->tmp, n);
			mtx_lock(&ssc->lock);
			ch->ptr = (ch->ptr + n) % ch->buf->bufsize;
		}
	}
	mtx_unlock(&ssc->lock);
	chn_intr(ch->chan);
	mtx_lock(&ssc->lock);
	if (!ssc->stopped)
		callout_reset(&ssc->callout, 1, evsnd_chan_io, ssc);
}

static int
evsnd_chan_trigger(kobj_t obj, void *data, int go)
{
	struct evsnd_chan *ch = data;
	struct evcore_snd_softc *ssc = ch->ssc;
	int rc = 0;

	(void)obj;
	mtx_lock(&ssc->lock);
	if (ssc->stopped) {
		mtx_unlock(&ssc->lock);
		return (0);
	}
	switch (go) {
	case PCMTRIG_START: {
		uint32_t rate = ch->buf->spd ? ch->buf->spd : 48000;
		ch->ptr = 0;
		ch->run = 1;
		mtx_unlock(&ssc->lock);
		rc = virtio_snd_pcm_setup_inst(0, ssc->stream_id, ch->buf->bufsize,
		    ch->buf->blksz, 2, 5 /* S16 */, evsnd_rate_code(rate));
		if (rc == 0)
			rc = virtio_snd_pcm_start_inst(0, ssc->stream_id, 1);
		mtx_lock(&ssc->lock);
		callout_reset(&ssc->callout, 1, evsnd_chan_io, ssc);
		break;
	}
	case PCMTRIG_STOP:
	case PCMTRIG_ABORT:
		ch->run = 0;
		callout_stop(&ssc->callout);
		mtx_unlock(&ssc->lock);
		(void)virtio_snd_pcm_start_inst(0, ssc->stream_id, 0);
		return (0);
	default:
		break;
	}
	mtx_unlock(&ssc->lock);
	return (rc);
}

static uint32_t
evsnd_chan_getptr(kobj_t obj, void *data)
{
	struct evsnd_chan *ch = data;

	(void)obj;
	return (ch->run ? ch->ptr : 0);
}

static struct pcmchan_caps *
evsnd_chan_getcaps(kobj_t obj, void *data)
{
	struct evsnd_chan *ch = data;

	(void)obj;
	return (ch->caps);
}

static kobj_method_t evsnd_chan_methods[] = {
	KOBJMETHOD(channel_init, evsnd_chan_init),
	KOBJMETHOD(channel_free, evsnd_chan_free),
	KOBJMETHOD(channel_setformat, evsnd_chan_setformat),
	KOBJMETHOD(channel_setspeed, evsnd_chan_setspeed),
	KOBJMETHOD(channel_setblocksize, evsnd_chan_setblocksize),
	KOBJMETHOD(channel_trigger, evsnd_chan_trigger),
	KOBJMETHOD(channel_getptr, evsnd_chan_getptr),
	KOBJMETHOD(channel_getcaps, evsnd_chan_getcaps),
	KOBJMETHOD_END
};
CHANNEL_DECLARE(evsnd_chan);

static int
evsnd_probe(device_t dev)
{
	device_set_desc(dev, "Easy Hypervisor virtio-snd PCM");
	return (0);
}

static int
evsnd_attach(device_t dev)
{
	struct evcore_snd_softc *ssc = device_get_softc(dev);
	struct evcore_softc *esc = evsnd_sc ? evsnd_sc->parent : NULL;
	char status[SND_STATUSLEN];

	if (esc == NULL)
		return (ENXIO);
	ssc->parent = esc;
	ssc->stream_id = evsnd_sc->stream_id;
	ssc->stopped = 0;
	mtx_init(&ssc->lock, device_get_nameunit(dev), "evsnd", MTX_DEF);
	callout_init_mtx(&ssc->callout, &ssc->lock, 0);
	ssc->tmp = malloc(32768, M_DEVBUF, M_WAITOK | M_ZERO);
	ssc->cap_fmts[0] = SND_FORMAT(AFMT_S16_LE, 2, 0);
	ssc->cap_fmts[1] = 0;
	ssc->caps = (struct pcmchan_caps){
		8000, 48000, ssc->cap_fmts, 0,
	};
	pcm_setflags(dev, pcm_getflags(dev) | SD_F_MPSAFE);
	pcm_init(dev, ssc);
	if (pcm_addchan(dev, PCMDIR_PLAY, &evsnd_chan_class, ssc) != 0)
		return (ENXIO);
	snprintf(status, SND_STATUSLEN, "on %s",
	    device_get_nameunit(device_get_parent(dev)));
	if (pcm_register(dev, status) != 0)
		return (ENXIO);
	evsnd_sc = ssc;
	device_printf(dev, "virtio-snd registered as sound(4) PCM\n");
	return (0);
}

static int
evsnd_detach(device_t dev)
{
	struct evcore_snd_softc *ssc = device_get_softc(dev);
	int err;

	mtx_lock(&ssc->lock);
	ssc->stopped = 1;
	mtx_unlock(&ssc->lock);
	callout_drain(&ssc->callout);
	err = pcm_unregister(dev);
	if (ssc->tmp)
		free(ssc->tmp, M_DEVBUF);
	mtx_destroy(&ssc->lock);
	return (err);
}

static device_method_t evsnd_methods[] = {
	DEVMETHOD(device_probe, evsnd_probe),
	DEVMETHOD(device_attach, evsnd_attach),
	DEVMETHOD(device_detach, evsnd_detach),
	DEVMETHOD_END
};

static driver_t evsnd_driver = {
	"evcore_snd",
	evsnd_methods,
	sizeof(struct evcore_snd_softc),
};

DRIVER_MODULE(evcore_snd, evcore, evsnd_driver, 0, 0);
MODULE_DEPEND(evcore_snd, sound, SOUND_MINVER, SOUND_PREFVER, SOUND_MAXVER);

static struct evcore_softc *evcore_sc;

static void
evcore_balloon_thread(void *arg)
{
	struct evcore_softc *sc = arg;

	while (!sc->balloon_stop) {
		uint32_t target;

		(void)virtio_balloon_config_actual();
		target = virtio_balloon_num_pages();
		while (virtio_balloon_actual() < target &&
		    sc->balloon_npages < EVBALLOON_MAX_PAGES) {
			vm_page_t m = vm_page_alloc_noobj(VM_ALLOC_WAITOK | VM_ALLOC_ZERO);
			uint32_t pfn;

			if (m == NULL)
				break;
			pfn = (uint32_t)(VM_PAGE_TO_PHYS(m) >> 12);
			if (virtio_balloon_inflate(&pfn, 1) != 1) {
				vm_page_free(m);
				break;
			}
			sc->balloon_pages[sc->balloon_npages++] = m;
		}
		while (virtio_balloon_actual() > target && sc->balloon_npages > 0) {
			vm_page_t m = sc->balloon_pages[sc->balloon_npages - 1];
			uint32_t pfn = (uint32_t)(VM_PAGE_TO_PHYS(m) >> 12);

			if (virtio_balloon_deflate(&pfn, 1) != 1)
				break;
			sc->balloon_npages--;
			vm_page_free(m);
		}
		pause_sbt("evbal", SBT_1MS * 100, 0, C_HARDCLOCK);
	}
	sc->balloon_kproc = NULL;
	kproc_exit(0);
}

static void
evcore_input_thread(void *arg)
{
	struct evcore_softc *sc = arg;
	uint8_t ev[8];

	while (!sc->input_stop) {
		int n = virtio_input_read_inst(sc->input_inst, ev);
		if (n == 1) {
			uint16_t ty = ev[0] | (ev[1] << 8);
			uint16_t code = ev[2] | (ev[3] << 8);
			int32_t val = (int32_t)(ev[4] | (ev[5] << 8) |
			    (ev[6] << 16) | ((uint32_t)ev[7] << 24));
			if (sc->evdev != NULL)
				evdev_push_event(sc->evdev, ty, code, val);
		} else {
			pause_sbt("evinput", SBT_1MS * 5, 0, C_HARDCLOCK);
		}
	}
	sc->input_kproc = NULL;
	kproc_exit(0);
}

static u_int
evcore_rng_read(void *buf, u_int max)
{
	int n;

	if (max > 64)
		max = 64;
	n = virtio_rng_read_inst(0, (uint8_t *)buf, max);
	return (n > 0 ? (u_int)n : 0);
}

/* ---- HAL implementation ---- */

/* MMIO accessors come from evcore_abi.h. */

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
	*mtime = (uint64_t)sb.st_mtim.tv_sec;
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
	error = kern_funlinkat(td, AT_FDCWD, p, FD_NONE, UIO_SYSSPACE, 0, 0);
	if (error == EPERM || error == EISDIR || error == EINVAL) {
		error = kern_frmdirat(td, AT_FDCWD, p, FD_NONE, UIO_SYSSPACE, 0);
	}
	return (error != 0 ? -error : 0);
}

static volatile int evcore_shutdown_mode = -1;

static int32_t
ops_shutdown(void *ctx, uint8_t mode)
{
	(void)ctx;
	/* Defer the reboot until the RPC reply has been transmitted by the poll thread. */
	evcore_shutdown_mode = (int)mode;
	return (0);
}


/* ---- process execution primitives (the job table lives in the Rust core) ---- */

#define EVPROC_MAX 16
struct evproc {
	int used;
	pid_t pid;
	int out_fd;
	int err_fd;
	int reaped;
	int code;
	int sig;
};
static struct evproc evprocs[EVPROC_MAX];
static struct mtx evproc_mtx;
static int evproc_mtx_inited;

static struct evproc *
evproc_find(pid_t pid)
{
	int i;

	for (i = 0; i < EVPROC_MAX; i++)
		if (evprocs[i].used && evprocs[i].pid == pid)
			return (&evprocs[i]);
	return (NULL);
}

struct evspawn_args {
	char *shell;
	char *argv[17];
	char *env[17];
	int argc;
	int envc;
	char *cwd;
	int out_wr;
	int err_wr;
};

static void
evproc_free_args(struct evspawn_args *sa)
{
	int i;

	if (sa == NULL)
		return;
	if (sa->shell != NULL)
		free(sa->shell, M_TEMP);
	if (sa->cwd != NULL)
		free(sa->cwd, M_TEMP);
	for (i = 0; i < 16; i++) {
		if (sa->argv[i] != NULL)
			free(sa->argv[i], M_TEMP);
		if (sa->env[i] != NULL)
			free(sa->env[i], M_TEMP);
	}
	free(sa, M_TEMP);
}

static void
evproc_child(void *arg, struct trapframe *frame)
{
	struct evspawn_args *sa = arg;
	struct thread *td = curthread;
	struct proc *p = td->td_proc;
	struct image_args iargs;
	struct vmspace *oldvmspace;
	int error, i, devnull;

	/* The kthread's pwddesc has no root/cwd; give the child the real root. */
	pwd_set_rootvnode();
	/* Child: wire stdout/stderr to the pipes, stdin to /dev/null. */
	if (kern_openat(td, AT_FDCWD, "/dev/null", UIO_SYSSPACE, O_RDONLY, 0) == 0) {
		devnull = td->td_retval[0];
		if (devnull != 0)
			(void)kern_dup(td, FDDUP_FIXED, 0, devnull, 0);
		if (devnull > 2)
			(void)kern_close(td, devnull);
	}
	(void)kern_dup(td, FDDUP_FIXED, 0, sa->out_wr, 1);
	(void)kern_dup(td, FDDUP_FIXED, 0, sa->err_wr, 2);
	if (sa->out_wr > 2)
		(void)kern_close(td, sa->out_wr);
	if (sa->err_wr > 2)
		(void)kern_close(td, sa->err_wr);
	if (sa->cwd != NULL)
		(void)kern_chdir(td, sa->cwd, UIO_SYSSPACE);
	char *eargv[20];
	int eargc;
	if (sa->shell != NULL) {
		eargv[0] = "/bin/sh";
		eargv[1] = "-c";
		eargv[2] = sa->shell;
		eargv[3] = NULL;
		eargc = 3;
	} else {
		eargc = sa->argc;
		for (i = 0; i < eargc && i < 17; i++)
			eargv[i] = sa->argv[i];
		eargv[eargc < 17 ? eargc : 17] = NULL;
	}
	memset(&iargs, 0, sizeof(iargs));
	error = exec_alloc_args(&iargs);
	if (error == 0 && (eargc == 0 || eargv[0] == NULL))
		error = ENOEXEC;
	if (error == 0)
		error = exec_args_add_fname(&iargs, eargv[0], UIO_SYSSPACE);
	for (i = 0; error == 0 && i < eargc; i++) {
		error = exec_args_add_arg(&iargs, eargv[i], UIO_SYSSPACE);
	}
	for (i = 0; error == 0 && i < sa->envc; i++)
		error = exec_args_add_env(&iargs, sa->env[i], UIO_SYSSPACE);
	if (error == 0) {
		memset(td->td_frame, 0, sizeof(*td->td_frame));
		oldvmspace = p->p_vmspace;
		error = kern_execve(td, &iargs, NULL, oldvmspace);
		if (error == EJUSTRETURN) {
			exec_cleanup(td, oldvmspace);
			evproc_free_args(sa);
			(void)frame;
			return; /* fork_exit() now returns to user mode as the new program */
		}
	}
	if (error != 0 && iargs.buf != NULL)
		exec_free_args(&iargs);
	evproc_free_args(sa);
	exit1(td, error == 0 ? 127 : error, 0);
}

static int32_t
ops_proc_spawn(void *ctx, const uint8_t *shell, size_t shell_len,
    const struct EvrpStr *argv, size_t argc, const uint8_t *cwd, size_t cwd_len,
    const struct EvrpStr *env, size_t envc, uint32_t timeout_sec, uint64_t *out_pid)
{
	struct thread *td = curthread;
	struct evspawn_args *sa;
	struct fork_req fr;
	struct proc *p2;
	struct thread *td2;
	int pfd[2], efd[2], error, i, slot = -1;

	(void)ctx;
	(void)timeout_sec;
	if (!evproc_mtx_inited) {
		mtx_init(&evproc_mtx, "evproc", NULL, MTX_DEF);
		evproc_mtx_inited = 1;
	}
	mtx_lock(&evproc_mtx);
	for (i = 0; i < EVPROC_MAX; i++)
		if (!evprocs[i].used) { slot = i; break; }
	mtx_unlock(&evproc_mtx);
	if (slot < 0)
		return (-12);
	sa = malloc(sizeof(*sa), M_TEMP, M_WAITOK | M_ZERO);
	if (shell_len > 0) {
		sa->shell = malloc(shell_len + 1, M_TEMP, M_WAITOK);
		memcpy(sa->shell, shell, shell_len);
		sa->shell[shell_len] = 0;
	}
	if (cwd_len > 0) {
		sa->cwd = malloc(cwd_len + 1, M_TEMP, M_WAITOK);
		memcpy(sa->cwd, cwd, cwd_len);
		sa->cwd[cwd_len] = 0;
	}
	if (argc > 0) {
		if (argc > 16) { error = E2BIG; goto fail; }
		for (i = 0; i < (int)argc; i++) {
			sa->argv[i] = malloc(argv[i].len + 1, M_TEMP, M_WAITOK);
			memcpy(sa->argv[i], argv[i].p, argv[i].len);
			sa->argv[i][argv[i].len] = 0;
		}
		sa->argv[argc] = NULL;
		sa->argc = (int)argc;
	}
	if (envc > 0) {
		if (envc > 16) { error = E2BIG; goto fail; }
		for (i = 0; i < (int)envc; i++) {
			sa->env[i] = malloc(env[i].len + 1, M_TEMP, M_WAITOK);
			memcpy(sa->env[i], env[i].p, env[i].len);
			sa->env[i][env[i].len] = 0;
		}
		sa->env[envc] = NULL;
		sa->envc = (int)envc;
	}
	error = kern_pipe(td, pfd, O_NONBLOCK, NULL, NULL);
	if (error != 0)
		goto fail;
	error = kern_pipe(td, efd, O_NONBLOCK, NULL, NULL);
	if (error != 0) {
		(void)kern_close(td, pfd[0]);
		(void)kern_close(td, pfd[1]);
		goto fail;
	}
	sa->out_wr = pfd[1];
	sa->err_wr = efd[1];
	/*
	 * The evcore kthread was created as a kernel process (FR2_KPROC), which sets
	 * PS_NOCLDWAIT on its signal actions.  Clear it so our children stay waitable.
	 */
	{
		struct proc *p1 = td->td_proc;
		if (p1->p_sigacts != NULL) {
			mtx_lock(&p1->p_sigacts->ps_mtx);
			p1->p_sigacts->ps_flag &= ~(PS_NOCLDWAIT | PS_CLDSIGIGN);
			mtx_unlock(&p1->p_sigacts->ps_mtx);
		}
	}
	bzero(&fr, sizeof(fr));
	fr.fr_flags = RFFDG | RFPROC | RFSTOPPED;
	fr.fr_procp = &p2;
	error = fork1(td, &fr);
	if (error != 0) {
		(void)kern_close(td, pfd[0]); (void)kern_close(td, pfd[1]);
		(void)kern_close(td, efd[0]); (void)kern_close(td, efd[1]);
		goto fail;
	}
	/* The evcore kthread inherits null_sysvec; use a real userland sysent (init's). */
	if (initproc != NULL && initproc->p_sysent != NULL)
		p2->p_sysent = initproc->p_sysent;
	td2 = FIRST_THREAD_IN_PROC(p2);
	cpu_fork_kthread_handler(td2, (void (*)(void *))evproc_child, sa);
	thread_lock(td2);
	TD_SET_CAN_RUN(td2);
	sched_add(td2, SRQ_BORING);
	/* Parent: drop the write ends so EOF is seen when the child exits. */
	(void)kern_close(td, pfd[1]);
	(void)kern_close(td, efd[1]);
	mtx_lock(&evproc_mtx);
	evprocs[slot].used = 1;
	evprocs[slot].pid = p2->p_pid;
	evprocs[slot].out_fd = pfd[0];
	evprocs[slot].err_fd = efd[0];
	evprocs[slot].reaped = 0;
	evprocs[slot].code = 0;
	evprocs[slot].sig = 0;
	mtx_unlock(&evproc_mtx);
	*out_pid = (uint64_t)p2->p_pid;
	return (0);
fail:
	evproc_free_args(sa);
	return (-error);
}

static int32_t
ops_proc_poll(void *ctx, uint64_t pid, uint8_t *out, size_t outcap, size_t *outlen,
    uint8_t *err, size_t errcap, size_t *errlen, uint8_t *exited,
    int32_t *code, int32_t *sig)
{
	struct thread *td = curthread;
	struct evproc *pr;
	struct iovec iov;
	struct uio auio;
	int error, status, out_fd, err_fd, reaped;

	(void)ctx;
	mtx_lock(&evproc_mtx);
	pr = evproc_find((pid_t)pid);
	if (pr == NULL) {
		mtx_unlock(&evproc_mtx);
		return (-3);
	}
	out_fd = pr->out_fd;
	err_fd = pr->err_fd;
	reaped = pr->reaped;
	mtx_unlock(&evproc_mtx);
	*outlen = 0;
	*errlen = 0;
	if (out_fd >= 0) {
		iov.iov_base = out;
		iov.iov_len = outcap;
		memset(&auio, 0, sizeof(auio));
		auio.uio_iov = &iov;
		auio.uio_iovcnt = 1;
		auio.uio_resid = outcap;
		auio.uio_segflg = UIO_SYSSPACE;
		auio.uio_rw = UIO_READ;
		auio.uio_td = td;
		error = kern_readv(td, out_fd, &auio);
		if (error == 0)
			*outlen = outcap - auio.uio_resid;
	}
	if (err_fd >= 0) {
		iov.iov_base = err;
		iov.iov_len = errcap;
		memset(&auio, 0, sizeof(auio));
		auio.uio_iov = &iov;
		auio.uio_iovcnt = 1;
		auio.uio_resid = errcap;
		auio.uio_segflg = UIO_SYSSPACE;
		auio.uio_rw = UIO_READ;
		auio.uio_td = td;
		error = kern_readv(td, err_fd, &auio);
		if (error == 0)
			*errlen = errcap - auio.uio_resid;
	}
	if (!reaped) {
		int close_out = -1, close_err = -1;

		status = 0;
		error = kern_wait(td, (pid_t)pid, &status, WNOHANG, NULL);
		if (error == 0 && td->td_retval[0] != 0) {
			mtx_lock(&evproc_mtx);
			pr = evproc_find((pid_t)pid);
			if (pr != NULL) {
				pr->reaped = 1;
				if (WIFEXITED(status)) {
					pr->code = WEXITSTATUS(status);
					pr->sig = 0;
				} else if (WIFSIGNALED(status)) {
					pr->code = -1;
					pr->sig = WTERMSIG(status);
				}
				/* Close the pipes after dropping evproc_mtx: kern_close() on a
				 * pipe with unread data runs pipeselwakeup() -> vm_map_remove(),
				 * which can sleep and trips WITNESS (lock order reversal /
				 * sleepable-after-non-sleepable) while holding a mutex. */
				close_out = pr->out_fd;
				close_err = pr->err_fd;
				pr->out_fd = -1;
				pr->err_fd = -1;
			}
			mtx_unlock(&evproc_mtx);
			if (close_out >= 0)
				(void)kern_close(td, close_out);
			if (close_err >= 0)
				(void)kern_close(td, close_err);
		}
	}
	mtx_lock(&evproc_mtx);
	pr = evproc_find((pid_t)pid);
	if (pr != NULL) {
		*exited = (uint8_t)pr->reaped;
		*code = pr->code;
		*sig = pr->sig;
		if (pr->reaped) {
			/* Release the table slot once the caller has observed the exit status.
			 * The job table in the Rust core drops the job right after this poll, so
			 * no further poll/kill for this pid is expected; keeping the slot would
			 * exhaust the 16-entry table after 16 EXEC requests. */
			pr->used = 0;
			pr->pid = 0;
		}
	} else {
		*exited = 1;
		*code = -1;
		*sig = 0;
	}
	mtx_unlock(&evproc_mtx);
	return (0);
}

static int32_t
ops_proc_kill(void *ctx, uint64_t pid)
{
	struct thread *td = curthread;
	int error;

	(void)ctx;
	error = kern_kill(td, (pid_t)pid, SIGKILL);
	return (error != 0 ? -error : 0);
}

static struct FileOpsTable evcore_ops = {
	.ctx = NULL,
	.read_file = ops_read_file,
	.write_file = ops_write_file,
	.stat_file = ops_stat_file,
	.list_dir = ops_list_dir,
	.delete_file = ops_delete_file,
	.proc_spawn = ops_proc_spawn,
	.proc_poll = ops_proc_poll,
	.proc_kill = ops_proc_kill,
	.shutdown = ops_shutdown,
	.gpu_fps = NULL,
	.display_add = NULL,
	.display_remove = NULL,
	.snd_params = NULL,
	.input_rate = NULL,
};


/* ---- real virtio-blk block device (GEOM g_disk) ---- */

static int evio_blk_next_unit;

static int
evio_blk_open(struct disk *dp)
{
	struct evio_blk_vol *vol = dp->d_drv1;

	if (vol == NULL || vol->sc == NULL || vol->sc->blk_inst < 0)
		return (ENXIO);
	return (0);
}

static int
evio_blk_close(struct disk *dp)
{
	(void)dp;
	return (0);
}

static void
evio_blk_strategy(struct bio *bp)
{
	struct evio_blk_vol *vol = bp->bio_disk->d_drv1;
	struct evcore_softc *sc = vol ? vol->sc : NULL;
	int rc;

	if (sc == NULL || sc->blk_inst < 0 || vol == NULL) {
		bp->bio_resid = bp->bio_bcount;
		bp->bio_error = ENXIO;
		bp->bio_flags |= BIO_ERROR;
		biodone(bp);
		return;
	}
	rc = 0;
	mtx_lock(&sc->blk_mtx);
	if (vol->read_only && bp->bio_cmd == BIO_WRITE) {
		rc = -EROFS;
	} else switch (bp->bio_cmd) {
	case BIO_READ:
		rc = virtio_blk_read_vol_inst(sc->blk_inst, vol->id,
		    (uint64_t)bp->bio_offset / 512, (uint8_t *)bp->bio_data,
		    (size_t)bp->bio_bcount);
		break;
	case BIO_WRITE:
		rc = virtio_blk_write_vol_inst(sc->blk_inst, vol->id,
		    (uint64_t)bp->bio_offset / 512, (const uint8_t *)bp->bio_data,
		    (size_t)bp->bio_bcount);
		break;
	case BIO_FLUSH:
		rc = virtio_blk_flush_vol_inst(sc->blk_inst, vol->id);
		if (rc >= 0)
			rc = 0;
		break;
	default:
		rc = -EOPNOTSUPP;
		break;
	}
	mtx_unlock(&sc->blk_mtx);
	if (bp->bio_cmd == BIO_READ || bp->bio_cmd == BIO_WRITE) {
		if (rc < 0 || rc != (int)bp->bio_bcount) {
			if (rc >= 0)
				rc = -EIO;
		} else {
			rc = 0;
		}
	}
	if (rc != 0) {
		bp->bio_resid = bp->bio_bcount;
		bp->bio_error = (rc < 0) ? -rc : rc;
		bp->bio_flags |= BIO_ERROR;
	} else {
		bp->bio_resid = 0;
		bp->bio_error = 0;
	}
	biodone(bp);
}

static struct evcore_softc *evcore_blk_sc;
static struct mtx evio_blk_vol_mtx;
static int evio_blk_vol_mtx_init;

/* Create the GEOM disk for volume `id` (0 = default disk, 1..N = hot-added). */
static struct evio_blk_vol *
evio_blk_vol_create(struct evcore_softc *sc, uint32_t id, uint64_t sectors,
    int read_only, uint32_t bs)
{
	struct evio_blk_vol *vol;
	struct disk *dp;

	if (sectors == 0 || bs < 512)
		return (NULL);
	vol = malloc(sizeof(*vol), M_DEVBUF, M_WAITOK | M_ZERO);
	vol->sc = sc;
	vol->id = id;
	vol->sectors = sectors;
	vol->read_only = read_only;
	dp = disk_alloc();
	dp->d_open = evio_blk_open;
	dp->d_close = evio_blk_close;
	dp->d_strategy = evio_blk_strategy;
	dp->d_name = "evio-blk";
	dp->d_unit = evio_blk_next_unit++;
	dp->d_drv1 = vol;
	dp->d_sectorsize = bs;
	dp->d_mediasize = (off_t)sectors * 512;
	dp->d_maxsize = 128 * 1024;
	dp->d_flags = DISKFLAG_CANFLUSHCACHE;
	dp->d_stripesize = bs;
	dp->d_stripeoffset = 0;
	vol->disk = dp;
	disk_create(dp, DISK_VERSION);
	if (id != 0)
		device_printf(sc->dev, "evio-blk: VOLUME_ADD id=%u sectors=%llu ro=%d -> /dev/%s%d\n",
		    (unsigned)id, (unsigned long long)sectors, read_only,
		    dp->d_name, dp->d_unit);
	return (vol);
}

static void
evio_blk_vol_destroy(struct evio_blk_vol *vol)
{
	if (vol == NULL)
		return;
	if (vol->id != 0)
		device_printf(vol->sc->dev, "evio-blk: VOLUME_REMOVE id=%u\n", (unsigned)vol->id);
	if (vol->disk != NULL) {
		disk_destroy(vol->disk);
		vol->disk = NULL;
	}
	free(vol, M_DEVBUF);
}

/* Phase G: evio control-plane callback for VOLUME_ADD / VOLUME_REMOVE. */
static int32_t
evio_blk_ctrl_volume(uint32_t volume, uint64_t sectors, uint8_t read_only, uint8_t add)
{
	struct evcore_softc *sc = evcore_blk_sc;
	struct evio_blk_vol *vol;
	uint32_t bs;

	if (sc == NULL || sc->blk_inst < 0)
		return (-19);
	if (volume == 0 || volume >= EVIO_BLK_MAX_VOLS)
		return (-22);
	if (!evio_blk_vol_mtx_init)
		return (-19);
	mtx_lock(&evio_blk_vol_mtx);
	if (add) {
		if (sc->blk_vols[volume] != NULL) {
			mtx_unlock(&evio_blk_vol_mtx);
			return (-17);
		}
		bs = virtio_blk_block_size_inst(sc->blk_inst);
		vol = evio_blk_vol_create(sc, volume, sectors, read_only != 0, bs);
		if (vol == NULL) {
			mtx_unlock(&evio_blk_vol_mtx);
			return (-12);
		}
		sc->blk_vols[volume] = vol;
		mtx_unlock(&evio_blk_vol_mtx);
		return (0);
	}
	vol = sc->blk_vols[volume];
	if (vol == NULL) {
		mtx_unlock(&evio_blk_vol_mtx);
		return (-2);
	}
	sc->blk_vols[volume] = NULL;
	mtx_unlock(&evio_blk_vol_mtx);
	evio_blk_vol_destroy(vol);
	return (0);
}

static int
evio_blk_attach(struct evcore_softc *sc, struct BarMap *bars)
{
	uint64_t cap;
	uint32_t bs;
	int inst, rc;

	inst = virtio_blk_alloc_inst();
	if (inst < 0)
		return (ENXIO);
	sc->blk_inst = inst;
	rc = virtio_blk_init_pci_inst(inst, &sc->hal, bars);
	if (rc != 0) {
		device_printf(sc->dev, "virtio_blk_init_pci_inst failed rc=%d\n", rc);
		virtio_blk_free_inst(inst);
		sc->blk_inst = -1;
		return (ENXIO);
	}
	cap = virtio_blk_capacity_inst(inst);
	bs = virtio_blk_block_size_inst(inst);
	if (cap == 0 || bs == 0) {
		device_printf(sc->dev, "virtio-blk invalid capacity/blocksize\n");
		virtio_blk_shutdown_inst(inst);
		sc->blk_inst = -1;
		return (ENXIO);
	}
	if (bs < 512)
		bs = 512;
	mtx_init(&sc->blk_mtx, "evio-blk", NULL, MTX_DEF);
	if (!evio_blk_vol_mtx_init) {
		mtx_init(&evio_blk_vol_mtx, "evio-blk-vol", NULL, MTX_DEF);
		evio_blk_vol_mtx_init = 1;
	}
	sc->blk_vols[0] = evio_blk_vol_create(sc, 0, cap, 0, bs);
	if (sc->blk_vols[0] == NULL) {
		virtio_blk_shutdown_inst(inst);
		sc->blk_inst = -1;
		return (ENXIO);
	}
	sc->blk_disk = sc->blk_vols[0]->disk;
	evcore_blk_sc = sc;
	device_printf(sc->dev, "virtio-blk /dev/%s%d cap=%ju bs=%u inst=%d\n",
	    sc->blk_disk->d_name, sc->blk_disk->d_unit, (uintmax_t)cap, bs, inst);
	return (0);
}

static void
evio_blk_detach(struct evcore_softc *sc)
{
	int i;

	if (evcore_blk_sc == sc)
		evcore_blk_sc = NULL;
	for (i = 0; i < EVIO_BLK_MAX_VOLS; i++) {
		if (sc->blk_vols[i] != NULL) {
			evio_blk_vol_destroy(sc->blk_vols[i]);
			sc->blk_vols[i] = NULL;
		}
	}
	sc->blk_disk = NULL;
	mtx_destroy(&sc->blk_mtx);
	if (sc->blk_inst >= 0) {
		virtio_blk_shutdown_inst(sc->blk_inst);
		sc->blk_inst = -1;
	}
}

/* ---- real virtio-net network interface (ifnet) ---- */

static int evio_net_next_unit;
static struct evcore_softc *evio_net_sc;

static int
evio_net_tx_one(struct evcore_softc *sc, const uint8_t *frame, size_t len)
{
	int rc;

	mtx_lock(&sc->net_mtx);
	rc = virtio_net_tx_inst(sc->net_inst, frame, len);
	mtx_unlock(&sc->net_mtx);
	return (rc);
}

static int
evio_net_transmit(if_t ifp, struct mbuf *m)
{
	struct evio_net_port *p = if_getsoftc(ifp);
	struct evcore_softc *sc = p ? p->sc : NULL;
	int len, rc;

	if (sc == NULL || sc->net_inst < 0 ||
	    (if_getdrvflags(ifp) & IFF_DRV_RUNNING) == 0) {
		if_inc_counter(ifp, IFCOUNTER_OERRORS, 1);
		m_freem(m);
		return (0);
	}
	if (m->m_next != NULL) {
		m = m_defrag(m, M_NOWAIT);
		if (m == NULL) {
			if_inc_counter(ifp, IFCOUNTER_OERRORS, 1);
			return (0);
		}
	}
	len = m->m_len;
	if (len < ETHER_HDR_LEN) {
		if_inc_counter(ifp, IFCOUNTER_OERRORS, 1);
		m_freem(m);
		return (0);
	}
	if (len < ETHER_MIN_LEN) {
		/* padding is done on the stack; frame is tiny */
		uint8_t pad[ETHER_MIN_LEN];

		bzero(pad, sizeof(pad));
		m_copydata(m, 0, len, (caddr_t)pad);
		rc = evio_net_tx_one(sc, pad, ETHER_MIN_LEN);
		len = ETHER_MIN_LEN;
	} else {
		rc = evio_net_tx_one(sc, (const uint8_t *)mtod(m, void *), len);
	}
	if (rc < 0) {
		if_inc_counter(ifp, IFCOUNTER_OERRORS, 1);
	} else {
		if_inc_counter(ifp, IFCOUNTER_OPACKETS, 1);
		if_inc_counter(ifp, IFCOUNTER_OBYTES, len);
	}
	m_freem(m);
	return (0);
}

static void
evio_net_qflush(if_t ifp)
{
	(void)ifp;
}

static int
evio_net_ioctl(if_t ifp, u_long cmd, caddr_t data)
{
	struct evio_net_port *p = if_getsoftc(ifp);
	struct evcore_softc *sc = p ? p->sc : NULL;

	switch (cmd) {
	case SIOCSIFFLAGS:
		if ((if_getflags(ifp) & IFF_UP) != 0) {
			if ((if_getdrvflags(ifp) & IFF_DRV_RUNNING) == 0) {
				if_setdrvflagbits(ifp, IFF_DRV_RUNNING, 0);
				if_link_state_change(ifp,
				    (sc != NULL && sc->net_inst >= 0 &&
				    virtio_net_link_up_inst(sc->net_inst)) ?
				    LINK_STATE_UP : LINK_STATE_DOWN);
			}
		} else {
			if_setdrvflagbits(ifp, 0, IFF_DRV_RUNNING);
		}
		return (0);
	default:
		return (ether_ioctl(ifp, cmd, data));
	}
}

static void
evio_net_init(void *arg)
{
	struct evio_net_port *p = arg;
	struct evcore_softc *sc = p->sc;
	if_t ifp = p->ifp;

	if_setdrvflagbits(ifp, IFF_DRV_RUNNING, 0);
	if_link_state_change(ifp,
	    (sc != NULL && sc->net_inst >= 0 &&
	    virtio_net_link_up_inst(sc->net_inst)) ?
	    LINK_STATE_UP : LINK_STATE_DOWN);
}

static int evio_net_thread_poll(struct evcore_softc *sc);

static void
evio_net_rx_thread(void *arg)
{
	struct evcore_softc *sc = arg;

	evio_net_thread_poll(sc);
	sc->net_thread_done = 1;
	kproc_exit(0);
}

/* Pick the port that receives a frame: match the destination MAC of a hot-added
 * port (1..N), otherwise fall back to the default port 0. */
static struct evio_net_port *
evio_net_lookup_rx(struct evcore_softc *sc, const uint8_t *frame, int n)
{
	struct evio_net_port *fallback = sc->net_ports[0];
	int i;

	if (n < 6)
		return (fallback);
	for (i = 1; i < EVIO_NET_MAX_PORTS; i++) {
		struct evio_net_port *p = sc->net_ports[i];
		if (p != NULL && memcmp(p->mac, frame, 6) == 0)
			return (p);
	}
	return (fallback);
}

static int
evio_net_thread_poll(struct evcore_softc *sc)
{
	uint8_t *buf;
	int n;

	CURVNET_SET(vnet0);
	buf = malloc(2048, M_DEVBUF, M_WAITOK);
	while (!sc->net_stop) {
		for (;;) {
			struct evio_net_port *p;
			if_t ifp;
			struct mbuf *m;
			struct epoch_tracker et;

			mtx_lock(&sc->net_mtx);
			n = virtio_net_rx_inst(sc->net_inst, buf, 2048);
			mtx_unlock(&sc->net_mtx);
			if (n <= 0)
				break;
			p = evio_net_lookup_rx(sc, buf, n);
			if (p == NULL || p->ifp == NULL)
				continue;
			ifp = p->ifp;
			if ((if_getdrvflags(ifp) & IFF_DRV_RUNNING) == 0)
				continue;
			m = m_getm2(NULL, n, M_NOWAIT, MT_DATA, M_PKTHDR);
			if (m == NULL) {
				if_inc_counter(ifp, IFCOUNTER_IQDROPS, 1);
				continue;
			}
			m_copyback(m, 0, n, (caddr_t)buf);
			m->m_pkthdr.len = n;
			m->m_pkthdr.rcvif = ifp;
			if_inc_counter(ifp, IFCOUNTER_IPACKETS, 1);
			if_inc_counter(ifp, IFCOUNTER_IBYTES, n);
			NET_EPOCH_ENTER(et);
			if_input(ifp, m);
			NET_EPOCH_EXIT(et);
		}
		{
			int up = (sc->net_inst >= 0) ?
			    virtio_net_link_up_inst(sc->net_inst) : 0;
			int i;
			for (i = 0; i < EVIO_NET_MAX_PORTS; i++) {
				struct evio_net_port *p = sc->net_ports[i];
				if_t ifp;
				if (p == NULL || p->ifp == NULL)
					continue;
				ifp = p->ifp;
				if ((if_getdrvflags(ifp) & IFF_DRV_RUNNING) == 0)
					continue;
				if (up && if_getlinkstate(ifp) != LINK_STATE_UP)
					if_link_state_change(ifp, LINK_STATE_UP);
				else if (!up && if_getlinkstate(ifp) != LINK_STATE_DOWN)
					if_link_state_change(ifp, LINK_STATE_DOWN);
			}
		}
		pause_sbt("evio-net", SBT_1MS, 0, C_HARDCLOCK);
	}
	free(buf, M_DEVBUF);
	CURVNET_RESTORE();
	return (0);
}

/* Create one ifnet on the shared virtio-net controller. id 0 = default port. */
static struct evio_net_port *
evio_net_port_create(struct evcore_softc *sc, uint32_t id, const uint8_t *mac)
{
	struct evio_net_port *p;
	if_t ifp;

	p = malloc(sizeof(*p), M_DEVBUF, M_WAITOK | M_ZERO);
	if (p == NULL)
		return (NULL);
	p->sc = sc;
	p->id = id;
	memcpy(p->mac, mac, 6);
	ifp = if_alloc(IFT_ETHER);
	if (ifp == NULL) {
		free(p, M_DEVBUF);
		return (NULL);
	}
	p->ifp = ifp;
	if_setsoftc(ifp, p);
	if_initname(ifp, "evio-net", evio_net_next_unit++);
	if_setflags(ifp, IFF_BROADCAST | IFF_SIMPLEX | IFF_MULTICAST);
	if_setbaudrate(ifp, IF_Gbps(10));
	if_setinitfn(ifp, evio_net_init);
	if_setioctlfn(ifp, evio_net_ioctl);
	if_settransmitfn(ifp, evio_net_transmit);
	if_setqflushfn(ifp, evio_net_qflush);
	if_setcapabilitiesbit(ifp, IFCAP_LINKSTATE, 0);
	ether_ifattach(ifp, mac);
	return (p);
}

static void
evio_net_port_destroy(struct evio_net_port *p)
{
	if (p == NULL)
		return;
	if (p->ifp != NULL) {
		ether_ifdetach(p->ifp);
		if_free(p->ifp);
		p->ifp = NULL;
	}
	free(p, M_DEVBUF);
}

/* Phase H: evio-channel control-plane callback for PORT_ADD / PORT_REMOVE. */
static int32_t
evio_net_ctrl_port(uint32_t port, const uint8_t *mac, uint8_t add)
{
	struct evcore_softc *sc = evio_net_sc;
	struct evio_net_port *p;
	int32_t rc = 0;

	if (sc == NULL || sc->net_inst < 0 || sc->net_ports[0] == NULL)
		return (-19);
	if (port == 0 || port >= EVIO_NET_MAX_PORTS)
		return (-22);
	/* The evio control-plane callback runs on the evcore kproc, whose curvnet is NULL;
	 * if_attach/ether_ifattach and if_detach require the default vnet context. */
	CURVNET_SET(vnet0);
	if (add) {
		if (mac == NULL) {
			rc = -22;
		} else if (sc->net_ports[port] != NULL) {
			rc = -17;
		} else {
			p = evio_net_port_create(sc, port, mac);
			if (p == NULL) {
				rc = -12;
			} else {
				sc->net_ports[port] = p;
				device_printf(sc->dev,
				    "evio-net: PORT_ADD id=%u mac=%02x:%02x:%02x:%02x:%02x:%02x -> %s\n",
				    (unsigned)port, mac[0], mac[1], mac[2], mac[3], mac[4], mac[5],
				    if_name(p->ifp));
			}
		}
	} else {
		p = sc->net_ports[port];
		if (p == NULL) {
			rc = -2;
		} else {
			sc->net_ports[port] = NULL;
			device_printf(sc->dev, "evio-net: PORT_REMOVE id=%u\n", (unsigned)port);
			evio_net_port_destroy(p);
		}
	}
	CURVNET_RESTORE();
	return (rc);
}

static int
evio_net_attach(struct evcore_softc *sc, struct BarMap *bars)
{
	struct evio_net_port *p0;
	uint8_t mac[6];
	int inst, rc;

	inst = virtio_net_alloc_inst();
	if (inst < 0)
		return (ENXIO);
	sc->net_inst = inst;
	rc = virtio_net_init_pci_inst(inst, &sc->hal, bars);
	if (rc != 0) {
		device_printf(sc->dev, "virtio_net_init_pci_inst failed rc=%d\n", rc);
		virtio_net_free_inst(inst);
		sc->net_inst = -1;
		return (ENXIO);
	}
	if (virtio_net_mac_inst(inst, mac) != 0 ||
	    (mac[0] == 0 && mac[1] == 0 && mac[2] == 0 &&
	    mac[3] == 0 && mac[4] == 0 && mac[5] == 0)) {
		mac[0] = 0x52; mac[1] = 0x54; mac[2] = 0x00;
		mac[3] = 0x12; mac[4] = 0x34; mac[5] = (uint8_t)(0x40 + inst);
	}
	mtx_init(&sc->net_mtx, "evio-net", NULL, MTX_DEF);
	p0 = evio_net_port_create(sc, 0, mac);
	if (p0 == NULL) {
		mtx_destroy(&sc->net_mtx);
		virtio_net_shutdown_inst(inst);
		sc->net_inst = -1;
		return (ENOMEM);
	}
	sc->net_ports[0] = p0;
	sc->net_if = p0->ifp;
	evio_net_sc = sc;
	sc->net_stop = 0;
	sc->net_thread_done = 0;
	rc = kproc_create(evio_net_rx_thread, sc, &sc->net_kproc, 0, 4, "evio-net");
	if (rc != 0) {
		device_printf(sc->dev, "kproc_create(evio-net) failed %d\n", rc);
		sc->net_ports[0] = NULL;
		sc->net_if = NULL;
		evio_net_port_destroy(p0);
		mtx_destroy(&sc->net_mtx);
		virtio_net_shutdown_inst(inst);
		sc->net_inst = -1;
		return (rc);
	}
	device_printf(sc->dev, "virtio-net %s mac=%02x:%02x:%02x:%02x:%02x:%02x inst=%d\n",
	    if_name(p0->ifp), mac[0], mac[1], mac[2], mac[3], mac[4], mac[5], inst);
	return (0);
}

static void
evio_net_detach(struct evcore_softc *sc)
{
	int i;

	if (evio_net_sc == sc)
		evio_net_sc = NULL;
	sc->net_stop = 1;
	for (i = 0; i < 200 && !sc->net_thread_done && sc->net_kproc != NULL; i++)
		pause_sbt("evio-netw", SBT_1MS, 0, C_HARDCLOCK);
	for (i = 0; i < EVIO_NET_MAX_PORTS; i++) {
		if (sc->net_ports[i] != NULL) {
			evio_net_port_destroy(sc->net_ports[i]);
			sc->net_ports[i] = NULL;
		}
	}
	sc->net_if = NULL;
	if (sc->net_inst >= 0) {
		virtio_net_shutdown_inst(sc->net_inst);
		sc->net_inst = -1;
	}
	mtx_destroy(&sc->net_mtx);
}

/* ---- worker thread ---- */

static void
evcore_thread(void *arg)
{
	struct evcore_softc *sc = arg;

	/* A kproc starts with an empty pwddesc (no root/cwd); the EVRP file ops use
	 * kern_openat/kern_statat which walk from pwd_rdir.  The module attaches
	 * before mountroot, so wait until rootvnode is set. */
	while (sc->attached && rootvnode == NULL)
		pause_sbt("evcorer", SBT_1MS, 0, C_HARDCLOCK);
	if (rootvnode != NULL)
		pwd_set_rootvnode();
	while (sc->attached) {
		if (sc->evio_evrp) {
			evio_channel_poll();
			virtio_rpc_poll_evio();
		} else {
			virtio_serial_poll();
			virtio_rpc_poll();
		}
		if (evcore_shutdown_mode >= 0) {
			/* Let the serial TX buffer drain the reply before rebooting. */
			DELAY(200000);
			if (evcore_shutdown_mode == 2)
				kern_reboot(RB_AUTOBOOT);
			else if (evcore_shutdown_mode == 1)
				kern_reboot(RB_HALT);
			else
				kern_reboot(RB_POWEROFF);
		}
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
	/* Modern non-transitional IDs: 0x1040 + virtio device type. 0x1000 is the transitional
	 * virtio-net-pci id (legacy BAR0 + modern windows + MSI-X). */
	if (!((did >= 0x1040 && did <= 0x107f) || did == 0x1000))
		return (ENXIO);
	if (did == 0x1042) {
		device_set_desc(dev, "Easy Hypervisor virtio-blk");
		return (BUS_PROBE_SPECIFIC);
	}
	if (did == 0x1044) {
		device_set_desc(dev, "Easy Hypervisor virtio-rng");
		return (BUS_PROBE_SPECIFIC);
	}
	if (did == 0x1045) {
		device_set_desc(dev, "Easy Hypervisor virtio-balloon");
		return (BUS_PROBE_SPECIFIC);
	}
	if (did == 0x1041 || did == 0x1000) {
		/* 0x1000 is the transitional virtio-net-pci id: the device still exposes the modern
		 * capability windows (BAR1 + MSI-X BAR2), so evcore drives it through the shared
		 * modern virtio-net core and owns PORT_ADD/PORT_REMOVE hotplug. */
		device_set_desc(dev, "Easy Hypervisor virtio-net");
		return (BUS_PROBE_SPECIFIC);
	}
	if (did == 0x1050) {
		device_set_desc(dev, "Easy Hypervisor virtio-gpu");
		return (BUS_PROBE_SPECIFIC);
	}
	if (did == 0x1052) {
		device_set_desc(dev, "Easy Hypervisor virtio-input");
		return (BUS_PROBE_SPECIFIC);
	}
	if (did == 0x1059) {
		device_set_desc(dev, "Easy Hypervisor virtio-snd");
		return (BUS_PROBE_SPECIFIC);
	}
	if (did == 0x106a) {
		device_set_desc(dev, "Easy Hypervisor evio-channel");
		return (BUS_PROBE_SPECIFIC);
	}
	if (did == 0x106b) {
		device_set_desc(dev, "Easy Hypervisor evio-shmem");
		return (BUS_PROBE_SPECIFIC);
	}
	device_set_desc(dev, "Easy Hypervisor virtio-serial");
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

/* ---- real virtio-gpu framebuffer + dirty-band flush (Phase I) ---- */

static uint64_t
evio_gpu_band_hash(const uint8_t *p, size_t n)
{
	uint64_t h = 1469598103934665603ULL;
	size_t i;

	for (i = 0; i + 8 <= n; i += 8) {
		uint64_t v;

		memcpy(&v, p + i, 8);
		h = (h ^ v) * 1099511628211ULL;
	}
	for (; i < n; i++)
		h = (h ^ p[i]) * 1099511628211ULL;
	return (h);
}

/* Scan every 16-row band of the framebuffer; coalesce adjacent dirty bands into
 * row ranges and send each range with virtio_gpu_flush_rect. Returns the number of
 * dirty bands found (0 when nothing changed). */
static uint32_t
evio_gpu_flush_dirty(struct evio_gpu_state *g)
{
	uint8_t *fb;
	uint32_t b, dirty = 0;

	if (!g->running || g->band_hash == NULL || g->band_dirty == NULL)
		return (0);
	fb = virtio_gpu_framebuffer();
	if (fb == NULL)
		return (0);
	for (b = 0; b < g->band_count; b++) {
		uint32_t y0 = b * EVIO_GPU_BAND_H;
		uint32_t y1 = y0 + EVIO_GPU_BAND_H;
		uint64_t h;

		if (y1 > g->height)
			y1 = g->height;
		h = evio_gpu_band_hash(fb + (size_t)y0 * g->stride,
		    (size_t)(y1 - y0) * g->stride);
		if (h != g->band_hash[b]) {
			g->band_hash[b] = h;
			g->band_dirty[b] = 1;
			dirty++;
		} else {
			g->band_dirty[b] = 0;
		}
	}
	if (dirty == 0)
		return (0);
	mtx_lock(&g->mtx);
	for (b = 0; b < g->band_count; ) {
		uint32_t b0, y0, y1;

		if (!g->band_dirty[b]) {
			b++;
			continue;
		}
		b0 = b;
		while (b < g->band_count && g->band_dirty[b])
			b++;
		y0 = b0 * EVIO_GPU_BAND_H;
		y1 = b * EVIO_GPU_BAND_H;
		if (y1 > g->height)
			y1 = g->height;
		(void)virtio_gpu_flush_rect(0, y0, g->width, y1 - y0);
	}
	mtx_unlock(&g->mtx);
	g->flushes++;
	g->dirty_bands += dirty;
	return (dirty);
}

static void
evio_gpu_flush_thread(void *arg)
{
	struct evio_gpu_state *g = arg;
	uint32_t total = 0;
	(void)total;

	pause_sbt("evio-gpu", SBT_1MS * 20, 0, C_HARDCLOCK);
	while (!g->stop) {
		total += evio_gpu_flush_dirty(g);
		pause_sbt("evio-gpu", SBT_1MS * 16, 0, C_HARDCLOCK);
	}
	g->done = 1;
	kproc_exit(0);
}

static int
evio_gpu_attach(struct evcore_softc *sc, struct BarMap *bars)
{
	struct evio_gpu_state *g = &sc->gpu;
	uint32_t x = 0, y = 0, w = 0, h = 0;
	int rc;

	memset(g, 0, sizeof(*g));
	g->sc = sc;
	g->running = 0;
	rc = virtio_gpu_init_pci(&sc->hal, bars);
	if (rc != 0) {
		device_printf(sc->dev, "virtio_gpu_init_pci failed rc=%d\n", rc);
		return (ENXIO);
	}
	(void)virtio_gpu_display_info(&x, &y, &w, &h);
	if (w == 0 || h == 0) {
		w = 1024;
		h = 768;
	}
	/* Create the scanout framebuffer at the host display size. */
	rc = virtio_gpu_framebuffer_init(w, h);
	if (rc != 0) {
		device_printf(sc->dev, "virtio_gpu_framebuffer_init %ux%u failed rc=%d\n",
		    w, h, rc);
		virtio_gpu_shutdown();
		return (ENXIO);
	}
	g->width = virtio_gpu_width();
	g->height = virtio_gpu_height();
	g->stride = virtio_gpu_stride();
	if (g->width == 0 || g->height == 0 || g->stride == 0) {
		virtio_gpu_shutdown();
		return (ENXIO);
	}
	g->band_count = (g->height + EVIO_GPU_BAND_H - 1) / EVIO_GPU_BAND_H;
	g->band_hash = malloc(g->band_count * sizeof(uint64_t), M_DEVBUF,
	    M_WAITOK | M_ZERO);
	g->band_dirty = malloc(g->band_count, M_DEVBUF, M_WAITOK | M_ZERO);
	mtx_init(&g->mtx, "evio-gpu", NULL, MTX_DEF);
	/* Paint the initial screen so the host scanout is not stale/black. */
	virtio_gpu_clear(0x20, 0x30, 0x40, 0xff);
	g->running = 1;
	g->stop = 0;
	g->done = 0;
	if (kproc_create(evio_gpu_flush_thread, g, &g->kproc, 0, 4, "evio-gpu") != 0) {
		device_printf(sc->dev, "kproc_create(evio-gpu) failed\n");
		g->running = 0;
		mtx_destroy(&g->mtx);
		free(g->band_hash, M_DEVBUF);
		free(g->band_dirty, M_DEVBUF);
		g->band_hash = NULL;
		g->band_dirty = NULL;
		virtio_gpu_shutdown();
		return (ENXIO);
	}
	device_printf(sc->dev, "evio-gpu: framebuffer %ux%u stride=%u bands=%u\n",
	    g->width, g->height, g->stride, g->band_count);
	return (0);
}

static void
evio_gpu_detach(struct evcore_softc *sc)
{
	struct evio_gpu_state *g = &sc->gpu;
	int i;

	if (!g->running)
		return;
	g->stop = 1;
	for (i = 0; i < 200 && !g->done && g->kproc != NULL; i++)
		pause_sbt("evio-gpuw", SBT_1MS, 0, C_HARDCLOCK);
	g->running = 0;
	mtx_destroy(&g->mtx);
	if (g->band_hash != NULL) {
		free(g->band_hash, M_DEVBUF);
		g->band_hash = NULL;
	}
	if (g->band_dirty != NULL) {
		free(g->band_dirty, M_DEVBUF);
		g->band_dirty = NULL;
	}
	virtio_gpu_shutdown();
	device_printf(sc->dev, "evio-gpu: stopped flushes=%u dirty_bands=%u\n",
	    g->flushes, g->dirty_bands);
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
	sc->blk_inst = -1;
	sc->net_inst = -1;
	pci_enable_busmaster(dev);

	error = evcore_map_bars(sc);
	if (error != 0) {
		evcore_unmap_bars(sc);
		return (error);
	}

	memset(&sc->hal, 0, sizeof(sc->hal));
	sc->hal.ctx = sc;
	sc->hal.mmio_read8 = ev_mmio_read8;
	sc->hal.mmio_write8 = ev_mmio_write8;
	sc->hal.mmio_read16 = ev_mmio_read16;
	sc->hal.mmio_write16 = ev_mmio_write16;
	sc->hal.mmio_read32 = ev_mmio_read32;
	sc->hal.mmio_write32 = ev_mmio_write32;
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
		error = evio_blk_attach(sc, &bars);
		if (error != 0) {
			evcore_unmap_bars(sc);
			return (error);
		}
		sc->blk_mode = 1;
		return (0);
	}

	if (pci_get_device(dev) == 0x1044) {
		struct EvRngTest t;

		ev_rng_selftest(&sc->hal, &bars, &t);
		if (t.init_rc != 0) {
			device_printf(dev, "virtio_rng_init_pci failed rc=%d\n", t.init_rc);
			evcore_unmap_bars(sc);
			return (ENXIO);
		}
		device_printf(dev, "rng feats=0x%jx n1=%d n2=%d data=%02x%02x%02x%02x\n",
		    (uintmax_t)t.feats, t.n1, t.n2, t.data[0], t.data[1], t.data[2], t.data[3]);
		device_printf(dev, t.pass ? "RNG_TEST PASS\n" : "RNG_TEST FAIL\n");
		/* Re-init after the selftest shut the device down and register as a
		 * native random(4) entropy source. */
		if (virtio_rng_init_pci_inst(0, &sc->hal, &bars) == 0) {
			sc->rng_src.rs_ident = "VirtIO Entropy Adapter (evcore)";
			sc->rng_src.rs_source = RANDOM_PURE_VIRTIO;
			sc->rng_src.rs_read = evcore_rng_read;
			sc->rng_src.rs_min_entropy = 0;
			random_source_register(&sc->rng_src);
			sc->rng_mode = 1;
			device_printf(dev, "virtio-rng registered as random(4) source\n");
			return (0);
		}
		evcore_unmap_bars(sc);
		return (ENXIO);
	}

	if (pci_get_device(dev) == 0x1045) {
		struct EvBalloonTest t;

		ev_balloon_selftest(&sc->hal, &bars, &t);
		if (t.init_rc != 0) {
			device_printf(dev, "virtio_balloon_init_pci failed rc=%d\n", t.init_rc);
			evcore_unmap_bars(sc);
			return (ENXIO);
		}
		device_printf(dev, "balloon feats=0x%jx num=%u inf=%d actual_inf=%u def=%d actual_def=%u\n",
		    (uintmax_t)t.feats, t.num_pages, t.inf_rc, t.actual_after_inf,
		    t.def_rc, t.actual_after_def);
		device_printf(dev, t.pass ? "BALLOON_TEST PASS\n" : "BALLOON_TEST FAIL\n");
		if (virtio_balloon_init_pci(&sc->hal, &bars) != 0) {
			evcore_unmap_bars(sc);
			return (ENXIO);
		}
		sc->balloon_stop = 0;
		sc->balloon_npages = 0;
		error = kproc_create(evcore_balloon_thread, sc, &sc->balloon_kproc,
		    0, 16, "evballoon");
		if (error != 0) {
			device_printf(dev, "kproc_create(evballoon) failed %d\n", error);
			virtio_balloon_shutdown();
			evcore_unmap_bars(sc);
			return (ENXIO);
		}
		device_printf(dev, "virtio-balloon registered as native balloon device\n");
		sc->balloon_mode = 1;
		return (0);
	}

	if (pci_get_device(dev) == 0x1041 || pci_get_device(dev) == 0x1000) {
		error = evio_net_attach(sc, &bars);
		if (error != 0) {
			evcore_unmap_bars(sc);
			return (error);
		}
		sc->net_mode = 1;
		return (0);
	}

	if (pci_get_device(dev) == 0x1052) {
		struct EvInputTest t;

		ev_input_selftest(&sc->hal, &bars, &t);
		if (t.init_rc != 0) {
			device_printf(dev, "virtio_input_init_pci failed rc=%d\n", t.init_rc);
			evcore_unmap_bars(sc);
			return (ENXIO);
		}
		device_printf(dev, "input name=\"%s\" has_key=%d feats=0x%jx\n",
		    t.name, t.has_key, (uintmax_t)t.feats);
		device_printf(dev, t.pass ? "INPUT_TEST PASS\n" : "INPUT_TEST FAIL\n");
		sc->input_inst = virtio_input_alloc_inst();
		if (sc->input_inst >= 0 &&
		    virtio_input_init_pci_inst(sc->input_inst, &sc->hal, &bars) == 0) {
			sc->evdev = evdev_alloc();
			if (sc->evdev != NULL) {
				uint8_t evb[128];
				int i;
				char nm[80];

				virtio_input_name_inst(sc->input_inst, (uint8_t *)nm, sizeof(nm));
				nm[sizeof(nm) - 1] = 0;
				evdev_set_name(sc->evdev, nm[0] ? nm : "Easy Hypervisor virtio-input");
				evdev_set_id(sc->evdev, 0x1af4, 0x1052, 1, 0);
				evdev_set_phys(sc->evdev, "evcore/input0");
				evdev_support_event(sc->evdev, EV_SYN);
				evdev_support_event(sc->evdev, EV_KEY);
				if (virtio_input_evbits_inst(sc->input_inst, EV_KEY, evb) == 0) {
					for (i = 0; i < 128 * 8 && i < KEY_CNT; i++)
						if (evb[i / 8] & (1 << (i % 8)))
							evdev_support_key(sc->evdev, i);
				}
				if (virtio_input_evbits_inst(sc->input_inst, EV_REL, evb) == 0) {
					int any = 0;
					for (i = 0; i < 128 * 8 && i < REL_CNT; i++)
						if (evb[i / 8] & (1 << (i % 8))) {
							evdev_support_event(sc->evdev, EV_REL);
							evdev_support_rel(sc->evdev, i);
							any = 1;
						}
					(void)any;
				}
				if (evdev_register(sc->evdev) == 0) {
					sc->input_mode = 1;
					sc->input_stop = 0;
					if (kproc_create(evcore_input_thread, sc, &sc->input_kproc,
					    0, 4, "evinput") != 0)
						sc->input_kproc = NULL;
					device_printf(dev, "virtio-input registered as evdev\n");
				} else {
					evdev_free(sc->evdev);
					sc->evdev = NULL;
					virtio_input_shutdown_inst(sc->input_inst);
					virtio_input_free_inst(sc->input_inst);
					sc->input_inst = -1;
				}
			} else {
				virtio_input_shutdown_inst(sc->input_inst);
				virtio_input_free_inst(sc->input_inst);
				sc->input_inst = -1;
			}
		}
		if (!sc->input_mode)
			evcore_unmap_bars(sc);
		return (0);
	}
	if (pci_get_device(dev) == 0x106a) {
		struct EvEvioTest t;

		ev_evio_selftest(&sc->hal, &bars, &t);
		if (t.ch_init_rc != 0) {
			device_printf(dev, "evio_channel_init_pci failed rc=%d\n", t.ch_init_rc);
			evcore_unmap_bars(sc);
			return (ENXIO);
		}
		device_printf(dev, "evio-channel state=%d send=%d recv=%d data=%.32s\n",
		    t.state, t.send_rc, t.recv_rc, t.data);
		device_printf(dev, t.ch_pass ? "EVIO_CHANNEL_TEST PASS\n" : "EVIO_CHANNEL_TEST FAIL\n");
		/*
		 * The self-test tears the channel down. Re-init and serve EVRP over
		 * evio-channel (channel 1) instead of virtio-serial.
		 */
		rc = evio_channel_init_pci(&sc->hal, &bars);
		if (rc != 0) {
			device_printf(dev, "evio_channel_init_pci (EVRP) failed rc=%d\n", rc);
			evcore_unmap_bars(sc);
			sc->evio_mode = 1;
			return (0);
		}
		evio_channel_connect(1);
		for (i = 0; i < 2000; i++) {
			evio_channel_poll();
			if (evio_channel_state() == 2)
				break;
			DELAY(1000);
		}
		if (evio_channel_state() != 2) {
			device_printf(dev, "evio-channel did not connect (state=%d)\n",
			    evio_channel_state());
			evcore_unmap_bars(sc);
			sc->evio_mode = 1;
			return (0);
		}
		rc = virtio_rpc_init(&evcore_ops, name, (uint8_t *)"fileos-freebsd-1");
		if (rc != 0) {
			device_printf(dev, "virtio_rpc_init (evio) failed rc=%d\n", rc);
			evcore_unmap_bars(sc);
			sc->evio_mode = 1;
			return (0);
		}
		sc->evio_evrp = 1;
		{
			int32_t crc = evio_ctrl_init(NULL, NULL);
			evio_ctrl_set_hotplug(evio_blk_ctrl_volume, evio_net_ctrl_port);
			device_printf(dev, "evio-ctrl: init=%d negotiated=%d caps=%x\n",
			    (int)crc, (int)evio_ctrl_negotiated(), (unsigned)evio_ctrl_caps());
		}
		sc->evio_mode = 1;
		sc->attached = 1;
		evcore_sc = sc;
		error = kproc_create(evcore_thread, sc, &sc->evio_kproc, 0, 16, "evcore");
		if (error != 0) {
			device_printf(dev, "kproc_create (evio) failed %d\n", error);
			sc->attached = 0;
			evcore_unmap_bars(sc);
			return (error);
		}
		device_printf(dev, "EVRP server running on evio-channel\n");
		return (0);
	}
	if (pci_get_device(dev) == 0x1050) {
		error = evio_gpu_attach(sc, &bars);
		if (error != 0) {
			evcore_unmap_bars(sc);
			return (error);
		}
		sc->gpu_mode = 1;
		return (0);
	}
	if (pci_get_device(dev) == 0x1059) {
		struct EvSndTest t;
		struct evcore_snd_softc *ssc;
		device_t snddev;

		ev_snd_selftest(&sc->hal, &bars, &t);
		if (t.init_rc != 0) {
			device_printf(dev, "virtio_snd_init_pci failed rc=%d\n", t.init_rc);
			evcore_unmap_bars(sc);
			return (ENXIO);
		}
		device_printf(dev, "snd streams=%u dir=%u setup=%d play=%d\n",
		    t.streams, t.direction, t.setup_rc, t.play_rc);
		device_printf(dev, t.pass ? "SND_TEST PASS\n" : "SND_TEST FAIL\n");
		sc->snd_mode = 1;
		if (virtio_snd_init_pci_inst(0, &sc->hal, &bars) != 0) {
			device_printf(dev, "virtio_snd_init_pci (native) failed\n");
			evcore_unmap_bars(sc);
			return (ENXIO);
		}
		ssc = malloc(sizeof(*ssc), M_DEVBUF, M_WAITOK | M_ZERO);
		ssc->parent = sc;
		ssc->stream_id = 0;
		ssc->stopped = 1;
		evsnd_sc = ssc;
		sc->snd_sc = ssc;
		snddev = device_add_child(dev, "evcore_snd", -1);
		if (snddev == NULL)
			device_printf(dev, "device_add_child(evcore_snd) failed\n");
		else
			device_probe_and_attach(snddev);
		return (0);
	}
	if (pci_get_device(dev) == 0x106b) {
		struct EvEvioTest t;

		ev_evio_selftest(&sc->hal, &bars, &t);
		if (t.shm_init_rc != 0) {
			device_printf(dev, "evio_shmem_init_pci failed rc=%d\n", t.shm_init_rc);
			evcore_unmap_bars(sc);
			return (ENXIO);
		}
		device_printf(dev, "evio-shmem base=%llx size=%llu notify=%d\n",
		    (unsigned long long)t.shm_base, (unsigned long long)t.shm_size, t.shm_notify_rc);
		device_printf(dev, t.shm_pass ? "EVIO_SHMEM_TEST PASS\n" : "EVIO_SHMEM_TEST FAIL\n");
		if (t.shm_base && t.shm_size >= 4096) {
			uint8_t *wb = (uint8_t *)pmap_mapdev((vm_paddr_t)t.shm_base,
			    (vm_size_t)t.shm_size);
			if (wb != NULL) {
				int32_t wrc = evio_shmem_win_init(wb, (size_t)t.shm_size, 256, 0, 0);
				device_printf(dev, "evio-shmem win: map=%p init=%d\n", wb, (int)wrc);
			}
		}
		evcore_unmap_bars(sc);
		sc->evio_mode = 1;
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
		evio_blk_detach(sc);
		evcore_unmap_bars(sc);
		sc->blk_mode = 0;
		return (0);
	}
	if (sc->net_mode) {
		evio_net_detach(sc);
		evcore_unmap_bars(sc);
		sc->net_mode = 0;
		return (0);
	}
	if (sc->gpu_mode) {
		evio_gpu_detach(sc);
		evcore_unmap_bars(sc);
		sc->gpu_mode = 0;
		return (0);
	}
	if (sc->balloon_mode) {
		int i;

		sc->balloon_stop = 1;
		if (sc->balloon_kproc != NULL) {
			while (sc->balloon_kproc != NULL)
				pause_sbt("evbal", SBT_1MS, 0, C_HARDCLOCK);
		}
		for (i = sc->balloon_npages - 1; i >= 0; i--) {
			vm_page_t m = sc->balloon_pages[i];
			uint32_t pfn = (uint32_t)(VM_PAGE_TO_PHYS(m) >> 12);

			(void)virtio_balloon_deflate(&pfn, 1);
			vm_page_free(m);
		}
		sc->balloon_npages = 0;
		virtio_balloon_shutdown();
		sc->balloon_mode = 0;
		evcore_unmap_bars(sc);
		return (0);
	}
	if (sc->rng_mode) {
		random_source_deregister(&sc->rng_src);
		virtio_rng_shutdown_inst(0);
		sc->rng_mode = 0;
		evcore_unmap_bars(sc);
		return (0);
	}
	if (sc->input_mode) {
		sc->input_stop = 1;
		if (sc->input_kproc != NULL) {
			while (sc->input_kproc != NULL)
				pause_sbt("evinput", SBT_1MS, 0, C_HARDCLOCK);
		}
		if (sc->evdev != NULL) {
			evdev_unregister(sc->evdev);
			evdev_free(sc->evdev);
			sc->evdev = NULL;
		}
		virtio_input_shutdown();
		sc->input_mode = 0;
		evcore_unmap_bars(sc);
		return (0);
	}
	if (sc->snd_mode && sc->snd_sc != NULL) {
		evsnd_sc = NULL;
		sc->snd_sc = NULL;
		virtio_snd_shutdown_inst(0);
		sc->snd_mode = 0;
	}
	if (sc->rng_mode || sc->balloon_mode ||
	    sc->input_mode || sc->snd_mode || sc->evio_mode) {
		sc->rng_mode = 0;
		sc->balloon_mode = 0;
		sc->net_mode = 0;
		sc->input_mode = 0;
		sc->snd_mode = 0;
		if (sc->evio_evrp) {
			sc->evio_evrp = 0;
			evio_channel_shutdown();
		}
		sc->evio_mode = 0;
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
		{
			static const uint16_t ids[] = {
				0x1041, 0x1042, 0x1043, 0x1044, 0x1045,
				0x1050, 0x1052, 0x1059, 0x106a, 0x106b,
			};
			for (size_t i = 0; i < sizeof(ids) / sizeof(ids[0]); i++) {
				dev = pci_find_device(0x1af4, ids[i]);
				if (dev != NULL && device_is_attached(dev)) {
					error = device_detach(dev);
					if (error != 0)
						printf("evcore: cannot detach in-tree virtio_pci(%04x): %d\n",
						    ids[i], error);
				}
			}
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
MODULE_DEPEND(evcore, evdev, 1, 1, 1);
MODULE_DEPEND(evcore, sound, SOUND_MINVER, SOUND_PREFVER, SOUND_MAXVER);
