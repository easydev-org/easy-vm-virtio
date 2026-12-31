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
#include <sys/reboot.h>
#include <sys/signalvar.h>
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
#include <sys/file.h>
#include <sys/filedesc.h>
#include <sys/wait.h>
#include <sys/exec.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/mutex.h>
#include <sys/buf.h>
#include <sys/conf.h>
#include <sys/disk.h>
#include <sys/disklabel.h>
#include <sys/dkio.h>
#include <sys/mbuf.h>
#include <sys/socket.h>
#include <sys/sockio.h>
#include <net/if.h>
#include <net/if_var.h>
#include <net/if_arp.h>
#include <netinet/if_ether.h>
#include <net/if_media.h>
#include <netinet/in.h>
#include <netinet/in_systm.h>
#include <netinet/ip.h>
#include <sys/syscallargs.h>
#include <sys/audioio.h>
#include <uvm/uvm_extern.h>
#include <machine/vmparam.h>

#include <machine/bus.h>
#include <machine/cpu.h>

#include <dev/pci/pcireg.h>
#include <dev/pci/pcivar.h>
#include <dev/pci/pcidevs.h>
#include <dev/audio_if.h>
#include <dev/wscons/wsconsio.h>
#include <dev/wscons/wsksymdef.h>
#include <dev/wscons/wsksymvar.h>
#include <dev/wscons/wskbdvar.h>
#include <uvm/uvm_extern.h>
#include <uvm/uvm_page.h>

#include "evcore_abi.h"

/* ABI structs and externs come from evcore_abi.h. */

/* ---- device softc ---- */

#define EVCORE_BARS 6
#define EVCORE_DMA_SIZE (4 * 1024 * 1024)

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
	int blk_mode;
	int rng_mode;
	int balloon_mode;
	int net_mode;
	int input_mode;
	int32_t input_inst;
	int gpu_mode;
	int snd_mode;
	int evio_mode;
	int rpc_evio;
	int port;
	struct proc *kproc;

	struct HalTable hal;

	/* Real virtio-blk disk (struct disk + bdevsw) */
	struct disk blk_dk;
	struct device blk_dev;
	int blk_inst;
	int blk_unit;
	struct mutex blk_mtx;
	/* Real virtio-net interface (arpcom/ifnet) */
	struct arpcom net_ac;
	struct ifmedia net_media;
	int net_inst;
	struct proc *net_proc;
	volatile int net_stop;
	volatile int net_done;
	struct mutex net_mtx;
	/* Native wscons keyboard (virtio-input) */
	struct device *wskbd;
	volatile int input_stop;
	volatile int input_done;
	struct proc *input_proc;
	/* Native virtio-balloon */
#define EVBALLOON_MAX_PAGES 8192
	struct vm_page *balloon_pages[EVBALLOON_MAX_PAGES];
	int balloon_npages;
	volatile int balloon_stop;
	volatile int balloon_done;
	struct proc *balloon_proc;
	/* Native virtio-snd -> audio(4) */
	u_int snd_stream_id;
	int snd_have_stream;
	volatile int snd_running;
	volatile int snd_stop;
	volatile int snd_done;
	volatile int snd_audio_attached;
	struct proc *snd_proc;
	void *snd_start;
	void *snd_end;
	int snd_blksize;
	void (*snd_intr)(void *);
	void *snd_intr_arg;
	u_int snd_rate;
	u_int snd_channels;
	u_int snd_bps;
	u_int snd_format;
	u_int snd_rate_code;
	u_int snd_fmt_code;
	void *snd_alloc_ptr[4];
	size_t snd_alloc_size[4];
};

/* ---- HAL implementation ---- */

/* MMIO accessors come from evcore_abi.h. */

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
	struct EvDmaBump b;
	int ok;

	b.base = sc->dma_va;
	b.pa = (uint64_t)sc->dma_pa;
	b.off = sc->dma_off;
	b.limit = sc->dma_len;
	ok = ev_dma_bump_alloc(&b, len, align, out);
	sc->dma_off = b.off;
	return (ok);
}

static void
h_dma_free(void *ctx, const struct DmaBuf *b)
{
	/* Raw chunks are only released when the whole region is freed at detach. */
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



/* ---- delete_file (VFS remove/rmdir, recursive optional) ---- */

static int
ev_unlink_path(const char *p)
{
	struct nameidata nd;
	struct vnode *vp;
	int error;

	NDINITAT(&nd, DELETE, LOCKPARENT | LOCKLEAF | KERNELPATH, UIO_SYSSPACE,
	    AT_FDCWD, p, curproc);
	error = namei(&nd);
	if (error != 0)
		return (error);
	vp = nd.ni_vp;
	if (vp->v_flag & VROOT) {
		error = EBUSY;
		goto abort;
	}
	if (vp->v_type == VDIR) {
		if (vp->v_mountedhere != NULL) {
			error = EBUSY;
			goto abort;
		}
		if (nd.ni_dvp == vp) {
			error = EINVAL;
			goto abort;
		}
		error = VOP_RMDIR(nd.ni_dvp, nd.ni_vp, &nd.ni_cnd);
	} else {
		(void)uvm_vnp_uncache(vp);
		error = VOP_REMOVE(nd.ni_dvp, nd.ni_vp, &nd.ni_cnd);
	}
	return (error);
abort:
	VOP_ABORTOP(nd.ni_dvp, &nd.ni_cnd);
	if (nd.ni_dvp == vp)
		vrele(nd.ni_dvp);
	else
		vput(nd.ni_dvp);
	vput(vp);
	return (error);
}

static int32_t
ev_delete_rec(const char *p, int recursive)
{
	char *list;
	char sub[1024];
	size_t plen;
	int error, i;
	uint32_t count, pos;

	if (!recursive) {
		error = ev_unlink_path(p);
		return (error == 0 ? 0 : -error);
	}
	list = malloc(4096, M_TEMP, M_WAITOK);
	error = ops_list_dir(NULL, (const uint8_t *)p, strlen(p),
	    (uint8_t *)list, 4096);
	if (error > 0) {
		memcpy(&count, list, 4);
		pos = 4;
		plen = strlen(p);
		for (i = 0; i < (int)count; i++) {
			uint32_t nl;
			if (pos + 4 > (uint32_t)error)
				break;
			memcpy(&nl, list + pos, 4);
			pos += 4;
			if (pos + nl > (uint32_t)error ||
			    plen + 1 + nl + 1 > sizeof(sub))
				break;
			memcpy(sub, p, plen);
			sub[plen] = '/';
			memcpy(sub + plen + 1, list + pos, nl);
			sub[plen + 1 + nl] = 0;
			pos += nl;
			(void)ev_delete_rec(sub, 1);
		}
	}
	free(list, M_TEMP, 4096);
	error = ev_unlink_path(p);
	return (error == 0 ? 0 : -error);
}

static int32_t
ops_delete_file(void *ctx, const uint8_t *path, size_t plen, uint8_t recursive)
{
	char p[512];
	int32_t ret;

	(void)ctx;
	if (ev_path(path, plen, p, sizeof(p)) != 0)
		return (-EINVAL);
	KERNEL_LOCK();
	ret = ev_delete_rec(p, recursive != 0);
	KERNEL_UNLOCK();
	return (ret);
}

/* ---- process execution primitives (the job table lives in the Rust core) ---- */

extern struct process *prfind(pid_t);
extern int dodup3(struct proc *, int, int, int, register_t *);
extern int dowait6(struct proc *, idtype_t, id_t, int *, int, struct rusage *,
    siginfo_t *, register_t *);


#define EVPROC_MAX 16
#define EVSINK_CAP 65536

struct evsink {
	struct mutex mtx;
	char *buf;
	size_t len;
	int eof;
};

static int evsink_read(struct file *, struct uio *, int);
static int evsink_write(struct file *, struct uio *, int);
static int evsink_ioctl(struct file *, u_long, caddr_t, struct proc *);
static int evsink_kqfilter(struct file *, struct knote *);
static int evsink_stat(struct file *, struct stat *, struct proc *);
static int evsink_close(struct file *, struct proc *);
static int evsink_seek(struct file *, off_t *, int, struct proc *);

static const struct fileops evsinkops = {
	.fo_read = evsink_read,
	.fo_write = evsink_write,
	.fo_ioctl = evsink_ioctl,
	.fo_kqfilter = evsink_kqfilter,
	.fo_stat = evsink_stat,
	.fo_close = evsink_close,
	.fo_seek = evsink_seek,
};

static int
evsink_read(struct file *fp, struct uio *uio, int flags)
{
	(void)fp;
	(void)uio;
	(void)flags;
	return (0);
}

static int
evsink_ioctl(struct file *fp, u_long com, caddr_t data, struct proc *p)
{
	(void)fp;
	(void)com;
	(void)data;
	(void)p;
	return (ENOTTY);
}

static int
evsink_kqfilter(struct file *fp, struct knote *kn)
{
	(void)fp;
	(void)kn;
	return (EINVAL);
}

static int
evsink_stat(struct file *fp, struct stat *sb, struct proc *p)
{
	(void)fp;
	(void)p;
	memset(sb, 0, sizeof(*sb));
	sb->st_mode = S_IFIFO | 0600;
	sb->st_nlink = 1;
	sb->st_blksize = 512;
	return (0);
}

static int
evsink_seek(struct file *fp, off_t *offset, int whence, struct proc *p)
{
	(void)fp;
	(void)offset;
	(void)whence;
	(void)p;
	return (ESPIPE);
}

static int
evsink_write(struct file *fp, struct uio *uio, int flags)
{
	struct evsink *sk = fp->f_data;
	char tmp[512];

	(void)flags;
	while (uio->uio_resid > 0) {
		size_t n = uio->uio_resid;
		if (n > sizeof(tmp))
			n = sizeof(tmp);
		if (uiomove(tmp, n, uio) != 0)
			return (EFAULT);
		mtx_enter(&sk->mtx);
		if (sk->len < EVSINK_CAP) {
			size_t room = EVSINK_CAP - sk->len;
			if (n > room)
				n = room;
			memcpy(sk->buf + sk->len, tmp, n);
			sk->len += n;
		}
		mtx_leave(&sk->mtx);
	}
	return (0);
}

static int
evsink_close(struct file *fp, struct proc *p)
{
	struct evsink *sk = fp->f_data;

	(void)p;
	if (sk != NULL) {
		mtx_enter(&sk->mtx);
		sk->eof = 1;
		mtx_leave(&sk->mtx);
	}
	fp->f_ops = NULL;
	fp->f_data = NULL;
	return (0);
}

static int ev_fd_close_if(struct proc *, int);

static struct evsink *
evsink_alloc(void)
{
	struct evsink *sk;

	sk = malloc(sizeof(*sk), M_TEMP, M_WAITOK | M_ZERO);
	sk->buf = malloc(EVSINK_CAP, M_TEMP, M_WAITOK);
	mtx_init(&sk->mtx, IPL_NONE);
	return (sk);
}

/* Child-side: install an evsink on fd 1 (out) or 2 (err). */
static int
evsink_attach(struct proc *p, struct evsink *sk, int target)
{
	struct file *fp;
	register_t rv;
	int fd, error;

	fdplock(p->p_fd);
	error = falloc(p, &fp, &fd);
	if (error != 0) {
		fdpunlock(p->p_fd);
		return (error);
	}
	fp->f_flag = FWRITE;
	fp->f_type = DTYPE_PIPE;
	fp->f_ops = &evsinkops;
	fp->f_data = sk;
	fdinsert(p->p_fd, fd, 0, fp);
	fdpunlock(p->p_fd);
	FRELE(fp, p);
	if (fd != target) {
		error = dodup3(p, fd, target, 0, &rv);
		(void)ev_fd_close_if(p, fd);
		if (error != 0)
			return (error);
	}
	return (0);
}

static void
evsink_free(struct evsink *sk)
{
	if (sk == NULL)
		return;
	free(sk->buf, M_TEMP, EVSINK_CAP);
	free(sk, M_TEMP, sizeof(*sk));
}

static int
ev_fd_close_if(struct proc *p, int fd)
{
	if (fd < 0)
		return (EBADF);
	if (fd_getfile(p->p_fd, fd) == NULL)
		return (EBADF);
	fdplock(p->p_fd);
	return (fdrelease(p, fd));
}

struct evproc {
	int used;
	int pid;
	struct evsink *out;
	struct evsink *err;
	int reaped;
	int code;
	int sig;
};
static struct evproc evprocs[EVPROC_MAX];

static struct evproc *
evproc_find(int pid)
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
	struct evsink *out;
	struct evsink *err;
};

static void
evproc_free_args(struct evspawn_args *sa)
{
	int i;

	if (sa == NULL)
		return;
	if (sa->shell != NULL)
		free(sa->shell, M_TEMP, strlen(sa->shell) + 1);
	if (sa->cwd != NULL)
		free(sa->cwd, M_TEMP, strlen(sa->cwd) + 1);
	for (i = 0; i < 17; i++) {
		if (sa->argv[i] != NULL)
			free(sa->argv[i], M_TEMP, strlen(sa->argv[i]) + 1);
		if (sa->env[i] != NULL)
			free(sa->env[i], M_TEMP, strlen(sa->env[i]) + 1);
	}
	free(sa, M_TEMP, sizeof(*sa));
}

static void
evproc_child(void *arg)
{
	struct evspawn_args *sa = arg;
	struct proc *p = curproc;
	char *eargv[20];
	char *eargv_p[20];
	char *eenv[17];
	char **uargv, **uenvp;
	char *upath;
	int eargc, envc, i, fd, error;
	register_t rv;
	size_t total, need, len;
	vaddr_t base, cur, addr;
	struct sys_execve_args ea;
	struct sys_open_args oa;
	struct sys_chdir_args ca;

	/* Make children waitable (kthread processes have SAS_NOCLDWAIT). */
	p->p_p->ps_sigacts->ps_sigflags &= ~SAS_NOCLDWAIT;
	/*
	 * evcore attaches during autoconf, before mountroot() sets rootvnode, and
	 * the host may already RPC (PING succeeds as soon as the port is up).
	 * Wait until the root filesystem is mounted before doing any lookups.
	 */
	while (rootvnode == NULL)
		tsleep(&rootvnode, 0, "evroot", MAX(1, hz / 10));
	/*
	 * The root filesystem is mounted read-only during early boot (before
	 * fsck and the rc scripts remount it read-write).  Wait for it to be
	 * writable before spawning: mkfs/mount/MAKEDEV need a writable root.
	 */
	while (rootvnode->v_mount != NULL &&
	    (rootvnode->v_mount->mnt_flag & MNT_RDONLY) != 0) {
		tsleep(&rootvnode, 0, "evroot", MAX(1, hz / 10));
	}
	/*
	 * Children forked from the evcore kthread inherit proc0's file descriptor
	 * table.  proc0 was set up before mountroot() and its fd_cdir/fd_rdir are
	 * still NULL, so namei() would dereference a NULL vnode for relative and
	 * absolute lookups.  Give the child a real cwd/root (rootvnode).
	 */
	if (p->p_fd->fd_cdir == NULL) {
		p->p_fd->fd_cdir = rootvnode;
		vref(p->p_fd->fd_cdir);
	}
	/*
	 * Keep fd_rdir NULL (like init and all normal OpenBSD processes):
	 * namei() falls back to rootvnode when fd_rdir is NULL, while
	 * domknodat() rejects mknod with EINVAL whenever fd_rdir is set.
	 */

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
	envc = sa->envc;
	for (i = 0; i < envc; i++)
		eenv[i] = sa->env[i];
	eenv[envc] = NULL;

	if (eargc == 0 || eargv[0] == NULL)
		goto fail;

	/* Build a small user stack blob holding strings and pointer vectors. */
	total = strlen("/dev/null") + 1;
	if (sa->cwd != NULL)
		total += strlen(sa->cwd) + 1;
	for (i = 0; i < eargc; i++)
		total += strlen(eargv[i]) + 1;
	for (i = 0; i < envc; i++)
		total += strlen(eenv[i]) + 1;
	total += (size_t)(eargc + 1 + envc + 1) * sizeof(char *);
	total = round_page(total + 32);
	addr = USRSTACK - total;
	if (uvm_map(&p->p_vmspace->vm_map, &addr, total, NULL,
	    UVM_UNKNOWN_OFFSET, 0,
	    UVM_MAPFLAG(PROT_READ | PROT_WRITE, PROT_MASK,
	    MAP_INHERIT_COPY, MADV_NORMAL,
	    UVM_FLAG_FIXED | UVM_FLAG_OVERLAY | UVM_FLAG_COPYONW |
	    UVM_FLAG_STACK)) != 0)
		goto fail;
	p->p_vmspace->vm_maxsaddr = (caddr_t)addr;
	p->p_vmspace->vm_minsaddr = (caddr_t)(addr + total);
	base = (vaddr_t)addr;
	cur = base;

	len = strlen("/dev/null") + 1;
	if (copyout("/dev/null", (caddr_t)cur, len) != 0)
		goto fail;
	{
		char *devnull_path = (char *)cur;
		cur += len;
		/* stdin <- /dev/null */
		SCARG(&oa, path) = devnull_path;
		SCARG(&oa, flags) = O_RDONLY;
		SCARG(&oa, mode) = 0;
		if (sys_open(p, &oa, &rv) == 0) {
			fd = (int)rv;
			if (fd != 0) {
				(void)dodup3(p, fd, 0, 0, &rv);
				if (fd > 2)
					(void)ev_fd_close_if(p, fd);
			}
		}
	}

	/* stdout/stderr <- capture sinks */
	if (sa->out != NULL)
		(void)evsink_attach(p, sa->out, 1);
	if (sa->err != NULL)
		(void)evsink_attach(p, sa->err, 2);

	/* cwd */
	if (sa->cwd != NULL) {
		len = strlen(sa->cwd) + 1;
		if (copyout(sa->cwd, (caddr_t)cur, len) != 0)
			goto fail;
		SCARG(&ca, path) = (char *)cur;
		cur += len;
		(void)sys_chdir(p, &ca, &rv);
	}

	/* strings */
	for (i = 0; i < eargc; i++) {
		len = strlen(eargv[i]) + 1;
		if (cur + len > base + total)
			goto fail;
		if (copyout(eargv[i], (caddr_t)cur, len) != 0)
			goto fail;
		eargv_p[i] = (char *)cur;
		cur += len;
	}
	upath = eargv_p[0];
	for (i = 0; i < envc; i++) {
		len = strlen(eenv[i]) + 1;
		if (cur + len > base + total)
			goto fail;
		if (copyout(eenv[i], (caddr_t)cur, len) != 0)
			goto fail;
		eenv[i] = (char *)cur;
		cur += len;
	}
	cur = roundup(cur, sizeof(char *));
	need = (size_t)(eargc + 1) * sizeof(char *);
	if (cur + need > base + total)
		goto fail;
	uargv = (char **)cur;
	{
		char *nullp = NULL;
		if (copyout(eargv_p, (caddr_t)cur, eargc * sizeof(char *)) != 0)
			goto fail;
		if (copyout(&nullp, (caddr_t)(cur + eargc * sizeof(char *)),
		    sizeof(char *)) != 0)
			goto fail;
	}
	cur += need;
	need = (size_t)(envc + 1) * sizeof(char *);
	if (cur + need > base + total)
		goto fail;
	uenvp = (char **)cur;
	{
		char *nullp = NULL;
		if (copyout(eenv, (caddr_t)cur, envc * sizeof(char *)) != 0)
			goto fail;
		if (copyout(&nullp, (caddr_t)(cur + envc * sizeof(char *)),
		    sizeof(char *)) != 0)
			goto fail;
	}

	SCARG(&ea, path) = upath;
	SCARG(&ea, argp) = uargv;
	SCARG(&ea, envp) = uenvp;
	error = sys_execve(p, &ea, &rv);
	if (error == EJUSTRETURN) {
		evproc_free_args(sa);
		KERNEL_UNLOCK();
		userret(p);
		return;
	}
fail:
	evproc_free_args(sa);
	exit1(p, 127, 0, EXIT_NORMAL);
}

static int32_t
ops_proc_spawn(void *ctx, const uint8_t *shell, size_t shell_len,
    const struct EvrpStr *argv, size_t argc, const uint8_t *cwd, size_t cwd_len,
    const struct EvrpStr *env, size_t envc, uint32_t timeout_sec, uint64_t *out_pid)
{
	struct proc *p = curproc;
	struct evspawn_args *sa;
	register_t rv;
	int error, i, slot = -1;

	(void)ctx;
	(void)timeout_sec;
	KERNEL_LOCK();
	for (i = 0; i < EVPROC_MAX; i++)
		if (!evprocs[i].used) { slot = i; break; }
	if (slot < 0) {
		KERNEL_UNLOCK();
		return (-ENOMEM);
	}
	if (argc > 16 || envc > 16) {
		KERNEL_UNLOCK();
		return (-E2BIG);
	}
	sa = malloc(sizeof(*sa), M_TEMP, M_WAITOK | M_ZERO);
	if (sa == NULL) {
		KERNEL_UNLOCK();
		return (-ENOMEM);
	}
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
	for (i = 0; i < (int)argc; i++) {
		sa->argv[i] = malloc(argv[i].len + 1, M_TEMP, M_WAITOK);
		memcpy(sa->argv[i], argv[i].p, argv[i].len);
		sa->argv[i][argv[i].len] = 0;
	}
	sa->argv[argc] = NULL;
	sa->argc = (int)argc;
	for (i = 0; i < (int)envc; i++) {
		sa->env[i] = malloc(env[i].len + 1, M_TEMP, M_WAITOK);
		memcpy(sa->env[i], env[i].p, env[i].len);
		sa->env[i][env[i].len] = 0;
	}
	sa->env[envc] = NULL;
	sa->envc = (int)envc;

	sa->out = evsink_alloc();
	sa->err = evsink_alloc();

	/* Children must stay waitable. */
	p->p_p->ps_sigacts->ps_sigflags &= ~SAS_NOCLDWAIT;

	error = fork1(p, FORK_FORK, evproc_child, sa, &rv, NULL);
	if (error != 0) {
		evsink_free(sa->out);
		evsink_free(sa->err);
		goto fail;
	}

	evprocs[slot].used = 1;
	evprocs[slot].pid = (int)rv;
	evprocs[slot].out = sa->out;
	evprocs[slot].err = sa->err;
	evprocs[slot].reaped = 0;
	evprocs[slot].code = 0;
	evprocs[slot].sig = 0;
	*out_pid = (uint64_t)rv;
	KERNEL_UNLOCK();
	return (0);
fail:
	evproc_free_args(sa);
	KERNEL_UNLOCK();
	return (-error);
}

static size_t
evsink_drain(struct evsink *sk, uint8_t *out, size_t cap, int *eof)
{
	size_t n;

	if (sk == NULL) {
		*eof = 1;
		return (0);
	}
	mtx_enter(&sk->mtx);
	n = sk->len;
	if (n > cap)
		n = cap;
	if (n > 0) {
		memcpy(out, sk->buf, n);
		if (n < sk->len)
			memmove(sk->buf, sk->buf + n, sk->len - n);
		sk->len -= n;
	}
	*eof = sk->eof && sk->len == 0;
	mtx_leave(&sk->mtx);
	return (n);
}

static int32_t
ops_proc_poll(void *ctx, uint64_t pid, uint8_t *out, size_t outcap, size_t *outlen,
    uint8_t *err, size_t errcap, size_t *errlen, uint8_t *exited,
    int32_t *code, int32_t *sig)
{
	struct evproc *pr;
	int status, error, oeof, eeof;

	(void)ctx;
	KERNEL_LOCK();
	pr = evproc_find((int)pid);
	if (pr == NULL) {
		KERNEL_UNLOCK();
		return (-ESRCH);
	}
	*outlen = evsink_drain(pr->out, out, outcap, &oeof);
	*errlen = evsink_drain(pr->err, err, errcap, &eeof);

	if (!pr->reaped) {
		register_t wrv = 0;
		status = 0;
		error = dowait6(curproc, P_PID, (id_t)pid, &status,
		    WEXITED | WNOHANG, NULL, NULL, &wrv);
		if (error == 0 && wrv != 0) {
			pr->reaped = 1;
			if (WIFEXITED(status)) {
				pr->code = WEXITSTATUS(status);
				pr->sig = 0;
			} else if (WIFSIGNALED(status)) {
				pr->code = -1;
				pr->sig = WTERMSIG(status);
			}
			/* Drain anything written just before exit. */
			if (*outlen < outcap)
				*outlen += evsink_drain(pr->out,
				    out + *outlen, outcap - *outlen, &oeof);
			if (*errlen < errcap)
				*errlen += evsink_drain(pr->err,
				    err + *errlen, errcap - *errlen, &eeof);
		}
	}
	if (pr->reaped) {
		*exited = 1;
		*code = pr->code;
		*sig = pr->sig;
		if (oeof && eeof) {
			evsink_free(pr->out);
			evsink_free(pr->err);
			pr->out = NULL;
			pr->err = NULL;
			pr->used = 0;
		}
	} else {
		*exited = 0;
		*code = 0;
		*sig = 0;
	}
	KERNEL_UNLOCK();
	return (0);
}

static int32_t
ops_proc_kill(void *ctx, uint64_t pid)
{
	struct process *pr;
	int error;

	(void)ctx;
	KERNEL_LOCK();
	pr = prfind((pid_t)pid);
	if (pr == NULL) {
		KERNEL_UNLOCK();
		return (0);
	}
	prsignal(pr, SIGKILL);
	error = 0;
	KERNEL_UNLOCK();
	return (error != 0 ? -error : 0);
}

static volatile int evcore_shutdown_mode = -1;

static int32_t
ops_shutdown(void *ctx, uint8_t mode)
{
	(void)ctx;
	evcore_shutdown_mode = (int)mode;
	return (0);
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
	.set_display = NULL,
	.gpu_fps = NULL,
	.display_add = NULL,
	.display_remove = NULL,
	.snd_params = NULL,
	.input_rate = NULL,
};


/* ---- real virtio-blk block device (OpenBSD struct disk + bdevsw) ---- */

#define EVIO_BLK_MAJOR 19	/* first bdevsw slot after the GENERIC built-ins (0..19) */

static int evio_blk_next_unit;
static struct evcore_softc *evio_blk_by_unit[16];

static struct evcore_softc *
evio_blk_sc(dev_t dev)
{
	int u = DISKUNIT(dev);

	if (u >= 0 && u < (int)nitems(evio_blk_by_unit))
		return (evio_blk_by_unit[u]);
	return (NULL);
}

int evio_blk_open(dev_t, int, int, struct proc *);

/* Character-device entry points for /dev/revio-blkNx: disk_readlabel() opens the raw
 * char device (blktochr(dev)) and closes it, which dispatches through cdevsw[].
 * We place them in cdevsw slot 19 (was kcov) in build-in-openbsd.sh. */
int
evio_blk_copen(dev_t dev, int oflags, int devtype, struct proc *p)
{
	return (evio_blk_open(dev, oflags, devtype, p));
}

int
evio_blk_cclose(dev_t dev, int fflag, int devtype, struct proc *p)
{
	(void)dev; (void)fflag; (void)devtype; (void)p;
	return (0);
}

int
evio_blk_read(dev_t dev, struct uio *uio, int ioflag)
{
	(void)dev; (void)uio; (void)ioflag;
	return (ENXIO);
}

int
evio_blk_write(dev_t dev, struct uio *uio, int ioflag)
{
	(void)dev; (void)uio; (void)ioflag;
	return (ENXIO);
}

int
evio_blk_open(dev_t dev, int oflags, int devtype, struct proc *p)
{
	struct evcore_softc *sc = evio_blk_sc(dev);
	int error;

	if (sc == NULL)
		return (ENXIO);
	if ((error = disk_lock(&sc->blk_dk)) != 0)
		return (error);
	if (sc->blk_dk.dk_openmask == 0)
		sc->blk_dk.dk_label->d_secsize = 512;
	error = disk_openpart(&sc->blk_dk, DISKPART(dev), devtype, 1);
	disk_unlock(&sc->blk_dk);
	return (error);
}

int
evio_blk_close(dev_t dev, int fflag, int devtype, struct proc *p)
{
	struct evcore_softc *sc = evio_blk_sc(dev);

	if (sc == NULL)
		return (ENXIO);
	disk_lock_nointr(&sc->blk_dk);
	disk_closepart(&sc->blk_dk, DISKPART(dev), devtype);
	disk_unlock(&sc->blk_dk);
	return (0);
}

void
evio_blk_strategy(struct buf *bp)
{
	struct evcore_softc *sc = evio_blk_sc(bp->b_dev);
	int rc, s;

	if (sc == NULL || sc->blk_inst < 0) {
		bp->b_error = ENXIO;
		bp->b_flags |= B_ERROR;
		bp->b_resid = bp->b_bcount;
		goto done;
	}
	if (bounds_check_with_label(bp, sc->blk_dk.dk_label) == -1)
		goto done;
	/* The disk layer gives bp->b_blkno relative to the start of the partition;
	 * add the partition offset (DL_GETPOFFSET, in DEV_BSIZE sectors). */
	{
		daddr_t psec = DL_GETPOFFSET(&sc->blk_dk.dk_label->d_partitions[DISKPART(bp->b_dev)]);
		uint64_t sector = (uint64_t)(psec + bp->b_blkno) * (DEV_BSIZE / 512);
		mtx_enter(&sc->blk_mtx);
		if (bp->b_flags & B_READ)
			rc = virtio_blk_read_inst(sc->blk_inst, sector,
			    (uint8_t *)bp->b_data, bp->b_bcount);
		else
			rc = virtio_blk_write_inst(sc->blk_inst, sector,
			    (const uint8_t *)bp->b_data, bp->b_bcount);
		mtx_leave(&sc->blk_mtx);
	}
	if (rc != bp->b_bcount) {
		bp->b_error = EIO;
		bp->b_flags |= B_ERROR;
		bp->b_resid = bp->b_bcount;
	} else
		bp->b_resid = 0;
done:
	s = splbio();
	biodone(bp);
	splx(s);
}

int
evio_blk_ioctl(dev_t dev, u_long cmd, caddr_t data, int fflag, struct proc *p)
{
	struct evcore_softc *sc = evio_blk_sc(dev);
	struct disklabel *lp;

	if (sc == NULL)
		return (ENXIO);
	lp = sc->blk_dk.dk_label;
	switch (cmd) {
	case DIOCGDINFO:
		*(struct disklabel *)data = *lp;
		return (0);
	case DIOCGPART:
		((struct partinfo *)data)->disklab = lp;
		((struct partinfo *)data)->part = &lp->d_partitions[DISKPART(dev)];
		return (0);
	case DIOCGPDINFO:
		*(struct disklabel *)data = *lp;
		return (0);
	default:
		return (ENOTTY);
	}
}

int
evio_blk_dump(dev_t dev, daddr_t blkno, caddr_t va, size_t size)
{
	(void)dev; (void)blkno; (void)va; (void)size;
	return (EIO);
}

daddr_t
evio_blk_size(dev_t dev)
{
	struct evcore_softc *sc = evio_blk_sc(dev);
	uint64_t cap;

	if (sc == NULL || sc->blk_inst < 0)
		return (0);
	cap = virtio_blk_capacity_inst(sc->blk_inst);
	return ((daddr_t)(cap * 512 / DEV_BSIZE));
}

static int
evio_blk_attach(struct evcore_softc *sc, struct BarMap *bars)
{
	struct disklabel *lp;
	uint64_t cap;
	uint32_t bs;
	int inst, rc;

	inst = virtio_blk_alloc_inst();
	if (inst < 0)
		return (ENXIO);
	sc->blk_inst = inst;
	rc = virtio_blk_init_pci_inst(inst, &sc->hal, bars);
	if (rc != 0) {
		printf("evcore: virtio_blk_init_pci_inst failed rc=%d\n", rc);
		virtio_blk_free_inst(inst);
		sc->blk_inst = -1;
		return (ENXIO);
	}
	cap = virtio_blk_capacity_inst(inst);
	bs = virtio_blk_block_size_inst(inst);
	if (cap == 0 || bs == 0) {
		virtio_blk_shutdown_inst(inst);
		sc->blk_inst = -1;
		return (ENXIO);
	}
	mtx_init(&sc->blk_mtx, IPL_BIO);
	sc->blk_unit = evio_blk_next_unit++;
	if (sc->blk_unit < (int)nitems(evio_blk_by_unit))
		evio_blk_by_unit[sc->blk_unit] = sc;
	memset(&sc->blk_dev, 0, sizeof(sc->blk_dev));
	snprintf(sc->blk_dev.dv_xname, sizeof(sc->blk_dev.dv_xname),
	    "evio-blk%d", sc->blk_unit);
	sc->blk_dev.dv_unit = sc->blk_unit;
	sc->blk_dev.dv_class = DV_DISK;
	/* disk_attach() takes a device_ref() and disk_attach_callback() drops it again;
	 * the embedded struct device is not a config_attach()'d device (dv_ref starts 0),
	 * so without an initial ref the callback's device_unref() would free the softc. */
	sc->blk_dev.dv_ref = 1;
	/* parsedisk()/setroot() search alldevs for DV_DISK devices by dv_xname; the embedded
	 * struct device was never config_attach()'d, so put it on the list ourselves. */
	TAILQ_INSERT_TAIL(&alldevs, &sc->blk_dev, dv_list);
	sc->blk_dk.dk_name = sc->blk_dev.dv_xname;
	disk_attach(&sc->blk_dev, &sc->blk_dk);
	lp = sc->blk_dk.dk_label;
	memset(lp, 0, sizeof(*lp));
	lp->d_secsize = 512;
	lp->d_nsectors = 63;
	lp->d_ntracks = 16;
	lp->d_secpercyl = lp->d_nsectors * lp->d_ntracks;
	lp->d_ncylinders = (u_int)(cap / lp->d_secpercyl);
	lp->d_type = DTYPE_ESDI;
	strlcpy(lp->d_typename, "virtio", sizeof(lp->d_typename));
	DL_SETDSIZE(lp, cap * 512 / DEV_BSIZE);
	DL_SETPOFFSET(&lp->d_partitions[0], 0);
	DL_SETPSIZE(&lp->d_partitions[0], DL_GETDSIZE(lp));
	lp->d_partitions[0].p_fstype = FS_BSDFFS;
	DL_SETPOFFSET(&lp->d_partitions[RAW_PART], 0);
	DL_SETPSIZE(&lp->d_partitions[RAW_PART], DL_GETDSIZE(lp));
	lp->d_partitions[RAW_PART].p_fstype = FS_UNUSED;
	lp->d_npartitions = RAW_PART + 1;
	lp->d_magic = DISKMAGIC;
	lp->d_magic2 = DISKMAGIC;
	lp->d_version = 1;
	lp->d_checksum = dkcksum(lp);
	/* Let the generic OpenBSD label reader spoof the GPT/MBR layout (the root
	 * partition is a GPT entry, not the whole disk).  It reads the disklabel
	 * inside the OpenBSD partition and fills d_partitions[0] with its offset
	 * and size.  If that fails, fall back to the whole-disk partition above. */
	{
		dev_t bdev = MAKEDISKDEV(EVIO_BLK_MAJOR, sc->blk_unit, RAW_PART);
		int lerr = readdisklabel(DISKLABELDEV(bdev), evio_blk_strategy, lp, 0);
		if (lerr != 0) {
			printf("evcore: evio-blk%u readdisklabel rc=%d, using whole-disk\n",
			    sc->blk_unit, lerr);
			memset(lp->d_partitions, 0, sizeof(lp->d_partitions));
			DL_SETPOFFSET(&lp->d_partitions[0], 0);
			DL_SETPSIZE(&lp->d_partitions[0], DL_GETDSIZE(lp));
			lp->d_partitions[0].p_fstype = FS_BSDFFS;
			DL_SETPOFFSET(&lp->d_partitions[RAW_PART], 0);
			DL_SETPSIZE(&lp->d_partitions[RAW_PART], DL_GETDSIZE(lp));
			lp->d_partitions[RAW_PART].p_fstype = FS_UNUSED;
			lp->d_npartitions = RAW_PART + 1;
			lp->d_checksum = dkcksum(lp);
		} else {
			printf("evcore: evio-blk%u part a off=%llu size=%llu\n",
			    sc->blk_unit,
			    (unsigned long long)DL_GETPOFFSET(&lp->d_partitions[0]),
			    (unsigned long long)DL_GETPSIZE(&lp->d_partitions[0]));
		}
	}
	printf("evcore: virtio-blk /dev/evio-blk%u cap=%llu bs=%u inst=%d\n",
	    sc->blk_unit, (unsigned long long)cap, bs, inst);
	return (0);
}


/* ---- real virtio-net network interface (OpenBSD arpcom/ifnet) ---- */

static int evio_net_next_unit;

static int
evio_net_tx_one(struct evcore_softc *sc, const uint8_t *frame, size_t len)
{
	int rc;

	mtx_enter(&sc->net_mtx);
	rc = virtio_net_tx_inst(sc->net_inst, frame, len);
	mtx_leave(&sc->net_mtx);
	return (rc);
}

static void
evio_net_start(struct ifnet *ifp)
{
	struct evcore_softc *sc = ifp->if_softc;
	struct mbuf *m;

	if ((ifp->if_flags & IFF_RUNNING) == 0 || sc == NULL || sc->net_inst < 0)
		return;
	while ((m = ifq_dequeue(&ifp->if_snd)) != NULL) {
		uint8_t pad[ETHER_MIN_LEN];
		const uint8_t *frame;
		int len, rc;

		if (m->m_pkthdr.len < ETHER_HDR_LEN) {
			ifp->if_oerrors++;
			m_freem(m);
			continue;
		}
		len = m->m_pkthdr.len;
		if (len < ETHER_MIN_LEN) {
			memset(pad, 0, sizeof(pad));
			m_copydata(m, 0, len, (caddr_t)pad);
			frame = pad;
			len = ETHER_MIN_LEN;
		} else {
			if (m->m_next != NULL) {
				if (m_defrag(m, M_DONTWAIT) != 0) {
					ifp->if_oerrors++;
					m_freem(m);
					continue;
				}
			}
			frame = (const uint8_t *)mtod(m, void *);
		}
		rc = evio_net_tx_one(sc, frame, len);
		if (rc < 0)
			ifp->if_oerrors++;
		else {
			ifp->if_opackets++;
			ifp->if_obytes += len;
		}
		m_freem(m);
	}
}

static int
evio_net_ioctl(struct ifnet *ifp, u_long cmd, caddr_t data)
{
	struct evcore_softc *sc = ifp->if_softc;
	struct ifreq *ifr = (struct ifreq *)data;

	switch (cmd) {
	case SIOCSIFFLAGS:
		if ((ifp->if_flags & IFF_UP) != 0) {
			if ((ifp->if_flags & IFF_RUNNING) == 0) {
				ifp->if_flags |= IFF_RUNNING;
				ifp->if_link_state = virtio_net_link_up_inst(sc->net_inst) ?
				    LINK_STATE_UP : LINK_STATE_DOWN;
				if_link_state_change(ifp);
			}
		} else {
			ifp->if_flags &= ~IFF_RUNNING;
		}
		return (0);
	case SIOCSIFMEDIA:
	case SIOCGIFMEDIA:
		return (ifmedia_ioctl(ifp, ifr, &sc->net_media, cmd));
	default:
		return (ether_ioctl(ifp, &sc->net_ac, cmd, data));
	}
}

static void
evio_net_media_status(struct ifnet *ifp, struct ifmediareq *ifmr)
{
	struct evcore_softc *sc = ifp->if_softc;

	ifmr->ifm_status = IFM_AVALID;
	if (virtio_net_link_up_inst(sc->net_inst))
		ifmr->ifm_status |= IFM_ACTIVE;
}

static int
evio_net_media_change(struct ifnet *ifp)
{
	(void)ifp;
	return (0);
}

static void evio_net_poll_proc(void *arg);

static void
evio_net_start_thread(void *arg)
{
	struct evcore_softc *sc = arg;

	if (kthread_create(evio_net_poll_proc, sc, &sc->net_proc, "evio-net") != 0)
		printf("evcore: kthread_create(evio-net) failed\n");
}

static void
evio_net_poll_proc(void *arg)
{
	struct evcore_softc *sc = arg;
	uint8_t *buf;

	buf = malloc(2048, M_DEVBUF, M_WAITOK);
	while (!sc->net_stop) {
		struct ifnet *ifp = &sc->net_ac.ac_if;
		int n, up;

		if ((ifp->if_flags & IFF_RUNNING) != 0 && sc->net_inst >= 0) {
			for (;;) {
				struct mbuf *m;
				struct mbuf_list ml;

				mtx_enter(&sc->net_mtx);
				n = virtio_net_rx_inst(sc->net_inst, buf, 2048);
				mtx_leave(&sc->net_mtx);
				if (n <= 0)
					break;
				if (n > MCLBYTES)
					continue;
				MGETHDR(m, M_DONTWAIT, MT_DATA);
				if (m == NULL)
					continue;
				if (n > MHLEN) {
					MCLGET(m, M_DONTWAIT);
					if ((m->m_flags & M_EXT) == 0) {
						m_freem(m);
						continue;
					}
				}
				memcpy(mtod(m, void *), buf, n);
				m->m_pkthdr.len = m->m_len = n;
				m->m_pkthdr.ph_ifidx = ifp->if_index;
				ifp->if_ipackets++;
				ifp->if_ibytes += n;
				ml_init(&ml);
				ml_enqueue(&ml, m);
				if_input(ifp, &ml);
			}
			up = virtio_net_link_up_inst(sc->net_inst);
			if (up && ifp->if_link_state != LINK_STATE_UP) {
				ifp->if_link_state = LINK_STATE_UP;
				if_link_state_change(ifp);
			} else if (!up && ifp->if_link_state != LINK_STATE_DOWN) {
				ifp->if_link_state = LINK_STATE_DOWN;
				if_link_state_change(ifp);
			}
		}
		tsleep_nsec(sc, PWAIT, "evio-net", 1000000);
	}
	free(buf, M_DEVBUF, 2048);
	sc->net_done = 1;
	kthread_exit(0);
}

static int
evio_net_attach(struct evcore_softc *sc, struct BarMap *bars)
{
	struct ifnet *ifp = &sc->net_ac.ac_if;
	uint8_t mac[ETHER_ADDR_LEN];
	int inst, rc;

	inst = virtio_net_alloc_inst();
	if (inst < 0)
		return (ENXIO);
	sc->net_inst = inst;
	rc = virtio_net_init_pci_inst(inst, &sc->hal, bars);
	if (rc != 0) {
		printf("evcore: virtio_net_init_pci_inst failed rc=%d\n", rc);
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
	memcpy(sc->net_ac.ac_enaddr, mac, ETHER_ADDR_LEN);
	mtx_init(&sc->net_mtx, IPL_NET);
	snprintf(ifp->if_xname, IFNAMSIZ, "evio-net%d", evio_net_next_unit++);
	ifp->if_softc = sc;
	ifp->if_flags = IFF_BROADCAST | IFF_SIMPLEX | IFF_MULTICAST;
	ifp->if_qstart = NULL;
	ifp->if_start = evio_net_start;
	ifp->if_ioctl = evio_net_ioctl;
	ifp->if_hardmtu = ETHERMTU;
	ifq_init_maxlen(&ifp->if_snd, 64);
	ifmedia_init(&sc->net_media, 0, evio_net_media_change, evio_net_media_status);
	ifmedia_add(&sc->net_media, IFM_ETHER | IFM_AUTO, 0, NULL);
	ifmedia_set(&sc->net_media, IFM_ETHER | IFM_AUTO);
	if_attach(ifp);
	ether_ifattach(ifp);
	ifp->if_link_state = virtio_net_link_up_inst(inst) ?
	    LINK_STATE_UP : LINK_STATE_DOWN;
	sc->net_stop = 0;
	sc->net_done = 0;
	/* Creating a kthread during autoconf is unsafe; defer until autoconf finishes. */
	kthread_create_deferred(evio_net_start_thread, sc);
	printf("evcore: virtio-net %s mac=%02x:%02x:%02x:%02x:%02x:%02x inst=%d\n",
	    ifp->if_xname, mac[0], mac[1], mac[2], mac[3], mac[4], mac[5], inst);
	return (0);
}


/* ---- native virtio-balloon ---- */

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
			struct vm_page *pg;
			uint32_t pfn;

			KERNEL_LOCK();
			pg = uvm_pagealloc(NULL, 0, NULL, UVM_PGA_ZERO);
			KERNEL_UNLOCK();
			if (pg == NULL)
				break;
			pfn = (uint32_t)(VM_PAGE_TO_PHYS(pg) >> PAGE_SHIFT);
			if (virtio_balloon_inflate(&pfn, 1) != 1) {
				KERNEL_LOCK();
				uvm_pagefree(pg);
				KERNEL_UNLOCK();
				break;
			}
			sc->balloon_pages[sc->balloon_npages++] = pg;
		}
		while (virtio_balloon_actual() > target && sc->balloon_npages > 0) {
			struct vm_page *pg = sc->balloon_pages[sc->balloon_npages - 1];
			uint32_t pfn = (uint32_t)(VM_PAGE_TO_PHYS(pg) >> PAGE_SHIFT);

			if (virtio_balloon_deflate(&pfn, 1) != 1)
				break;
			sc->balloon_npages--;
			KERNEL_LOCK();
			uvm_pagefree(pg);
			KERNEL_UNLOCK();
		}
		tsleep_nsec(sc, PWAIT, "evballoon", 100000000);
	}
	sc->balloon_done = 1;
	sc->balloon_proc = NULL;
	kthread_exit(0);
}

static void
evcore_balloon_start(void *arg)
{
	struct evcore_softc *sc = arg;

	sc->balloon_stop = 0;
	sc->balloon_done = 0;
	sc->balloon_npages = 0;
	if (kthread_create(evcore_balloon_thread, sc, &sc->balloon_proc,
	    "evballoon") != 0) {
		printf("evcore: kthread_create(evballoon) failed\n");
		sc->balloon_mode = 0;
		return;
	}
	printf("evcore: virtio-balloon registered as native balloon device\n");
}

/* ---- native virtio-input -> wscons keyboard ---- */

extern const struct wskbd_mapdata pckbd_keymapdata;

static int
ev_wskbd_enable(void *cookie, int on)
{
	(void)cookie; (void)on;
	return (0);
}

static void
ev_wskbd_set_leds(void *cookie, int leds)
{
	(void)cookie; (void)leds;
}

static int
ev_wskbd_ioctl(void *cookie, u_long cmd, caddr_t data, int flag, struct proc *p)
{
	(void)cookie; (void)cmd; (void)data; (void)flag; (void)p;
	return (0);
}

static const struct wskbd_accessops ev_wskbd_accessops = {
	ev_wskbd_enable,
	ev_wskbd_set_leds,
	ev_wskbd_ioctl,
};

static void evcore_input_thread(void *arg);
extern struct cfdriver wskbd_cd;

/* Only accept the wskbd driver here: a generic config_found() would also match
 * `audio* at evcore?` against wskbddev_attach_args (whose first int is 0 =
 * AUDIODEV_TYPE_AUDIO) and crash in audio_attach(). */
static int
evcore_wskbd_submatch(struct device *parent, void *match, void *aux)
{
	struct cfdata *cf = match;

	(void)parent; (void)aux;
	return (cf->cf_driver == &wskbd_cd);
}

/* Called during autoconf (from evcore_attach) so config_found_sm() attaches the
 * wscons keyboard child at the normal autoconf time, like pckbd/ukbd do. */
static void
evcore_input_attach(struct evcore_softc *sc)
{
	struct device *kbd;
	struct wskbddev_attach_args a;

	memset(&a, 0, sizeof(a));
	a.console = 0;
	a.keymap = &pckbd_keymapdata;
	a.accessops = &ev_wskbd_accessops;
	a.accesscookie = sc;
	kbd = config_found_sm(&sc->sc_dev, &a, wskbddevprint, evcore_wskbd_submatch);
	if (kbd == NULL) {
		printf("evcore: config_found(wskbd) failed\n");
		virtio_input_shutdown_inst(sc->input_inst);
		virtio_input_free_inst(sc->input_inst);
		sc->input_inst = -1;
		sc->input_mode = 0;
		return;
	}
	sc->wskbd = kbd;
	sc->input_stop = 0;
	sc->input_done = 0;
	printf("evcore: virtio-input registered as wskbd (%s)\n",
	    kbd->dv_xname);
}

static void
evcore_input_start(void *arg)
{
	struct evcore_softc *sc = arg;

	if (sc->wskbd == NULL)
		return;
	if (kthread_create(evcore_input_thread, sc, &sc->input_proc, "evinput") != 0) {
		printf("evcore: kthread_create(evinput) failed\n");
		sc->wskbd = NULL;
		virtio_input_shutdown_inst(sc->input_inst);
		virtio_input_free_inst(sc->input_inst);
		sc->input_inst = -1;
		sc->input_mode = 0;
		return;
	}
}

static void
evcore_input_thread(void *arg)
{
	struct evcore_softc *sc = arg;
	uint8_t ev[8];

	while (!sc->input_stop) {
		int n = virtio_input_read_inst(sc->input_inst, ev);
		if (n == 1) {
			uint16_t ty = (uint16_t)(ev[0] | (ev[1] << 8));
			uint16_t code = (uint16_t)(ev[2] | (ev[3] << 8));
			uint32_t val = (uint32_t)(ev[4] | (ev[5] << 8) |
			    (ev[6] << 16) | ((uint32_t)ev[7] << 24));
			if (ty == 1 && sc->wskbd != NULL) { /* EV_KEY */
				u_int wtype = val ? WSCONS_EVENT_KEY_DOWN :
				    WSCONS_EVENT_KEY_UP;
				KERNEL_LOCK();
				wskbd_input(sc->wskbd, wtype, (int)code);
				KERNEL_UNLOCK();
			}
		} else {
			tsleep_nsec(sc, PWAIT, "evinput", 2000000);
		}
	}
	sc->input_done = 1;
	kthread_exit(0);
}

/* ---- native virtio-snd -> audio(4) ---- */

extern void audio_pintr(void *);

static u_int
evsnd_virtio_fmt(int enc, int precision)
{
	if (enc != AUDIO_ENCODING_SLINEAR_LE && enc != AUDIO_ENCODING_SLINEAR_BE)
		return (0xff);
	if (precision == 8)
		return (3);	/* S8 */
	if (precision == 16)
		return (5);	/* S16 */
	if (precision == 32)
		return (17);	/* S32 */
	return (0xff);
}

static u_int
evsnd_virtio_rate(u_int rate)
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
	default: return (0xff);
	}
}

static int
evsnd_open(void *v, int flags)
{
	(void)v; (void)flags;
	return (0);
}

static void
evsnd_close(void *v)
{
	(void)v;
}

static int
evsnd_set_params(void *v, int setmode, int usemode,
    struct audio_params *play, struct audio_params *rec)
{
	struct evcore_softc *sc = v;
	u_int fmt, rate;

	(void)setmode; (void)usemode;
	fmt = evsnd_virtio_fmt(play->encoding, play->precision);
	rate = evsnd_virtio_rate(play->sample_rate);
	if (fmt == 0xff)
		fmt = evsnd_virtio_fmt(AUDIO_ENCODING_SLINEAR_LE, 16);
	if (rate == 0xff)
		rate = evsnd_virtio_rate(48000);
	if (fmt == 0xff || rate == 0xff)
		return (EINVAL);
	play->encoding = AUDIO_ENCODING_SLINEAR_LE;
	play->precision = (fmt == 5) ? 16 : (fmt == 3 ? 8 : 32);
	play->bps = play->precision / 8;
	play->msb = 1;
	play->channels = (play->channels < 1 || play->channels > 2) ? 2 : play->channels;
	play->sample_rate = (rate == 6) ? 44100 : (rate == 7 ? 48000 : play->sample_rate);
	*rec = *play;
	sc->snd_fmt_code = fmt;
	sc->snd_rate_code = rate;
	sc->snd_rate = play->sample_rate;
	sc->snd_channels = play->channels;
	sc->snd_bps = play->bps;
	return (0);
}

static int
evsnd_round_blocksize(void *v, int blk)
{
	(void)v;
	return ((blk + 63) & ~63);
}

static int
evsnd_round_blocksize_dummy(void *v, int blk)
{
	return (evsnd_round_blocksize(v, blk));
}

static int
evsnd_halt_output(void *v)
{
	struct evcore_softc *sc = v;

	sc->snd_running = 0;
	wakeup(&sc->snd_running);
	(void)virtio_snd_pcm_start_inst(0, sc->snd_stream_id, 0);
	return (0);
}

static int
evsnd_halt_input(void *v)
{
	(void)v;
	return (0);
}

static int
evsnd_set_port(void *v, mixer_ctrl_t *cp)
{
	(void)v; (void)cp;
	return (EINVAL);
}

static int
evsnd_get_port(void *v, mixer_ctrl_t *cp)
{
	(void)v; (void)cp;
	return (EINVAL);
}

static int
evsnd_query_devinfo(void *v, mixer_devinfo_t *dp)
{
	(void)v; (void)dp;
	return (ENXIO);
}

static void *
evsnd_allocm(void *v, int direction, size_t size, int pool, int flags)
{
	struct evcore_softc *sc = v;
	void *ptr;
	int i;

	(void)direction;
	ptr = malloc(size, pool, flags | M_ZERO);
	if (!ptr)
		return (NULL);
	for (i = 0; i < 4; i++) {
		if (sc->snd_alloc_ptr[i] == NULL) {
			sc->snd_alloc_ptr[i] = ptr;
			sc->snd_alloc_size[i] = size;
			break;
		}
	}
	return (ptr);
}

static void
evsnd_freem(void *v, void *ptr, int pool)
{
	struct evcore_softc *sc = v;
	int i;

	for (i = 0; i < 4; i++) {
		if (sc->snd_alloc_ptr[i] == ptr) {
			free(ptr, pool, sc->snd_alloc_size[i]);
			sc->snd_alloc_ptr[i] = NULL;
			sc->snd_alloc_size[i] = 0;
			return;
		}
	}
}

static size_t
evsnd_round_buffersize(void *v, int direction, size_t size)
{
	(void)v; (void)direction;
	return (size);
}

static void
evsnd_thread(void *arg)
{
	struct evcore_softc *sc = arg;
	u_int frame_bytes;
	u_int pos = 0;
	uint8_t *tmp = malloc(32768, M_DEVBUF, M_WAITOK);
	size_t ring_bytes;
	int primed = 0;

	while (!sc->snd_stop) {
		if (!sc->snd_running || sc->snd_start == NULL ||
		    sc->snd_blksize <= 0) {
			tsleep_nsec(&sc->snd_running, PWAIT, "evsnd",
			    10000000);
			continue;
		}
		ring_bytes = (uint8_t *)sc->snd_end - (uint8_t *)sc->snd_start;
		if (sc->snd_blksize > 32768 || ring_bytes == 0) {
			tsleep_nsec(&sc->snd_running, PWAIT, "evsnd",
			    10000000);
			continue;
		}
		if (pos + sc->snd_blksize > ring_bytes)
			pos = 0;
		/* First block of a playback start: emit a non-silent 440 Hz
		 * stereo S16 triangle so the QEMU audiostream produces real
		 * samples even when the client's ring is silent. */
		if (!primed) {
			int16_t *p = (int16_t *)tmp;
			u_int nframes = (u_int)sc->snd_blksize /
			    (sc->snd_channels * sc->snd_bps);
			u_int phase = 0;
			for (u_int f = 0; f < nframes; f++) {
				u_int ph = phase % 109;
				int16_t v = (int16_t)(ph < 54
				    ? (int32_t)ph * 1213 - 32768
				    : (int32_t)(108 - ph) * 1213 - 32768);
				if (sc->snd_channels >= 2 && sc->snd_bps == 2) {
					p[f * 2] = v;
					p[f * 2 + 1] = v;
				} else if (sc->snd_bps == 2) {
					p[f] = v;
				}
				phase++;
			}
			primed = 1;
		} else {
			memcpy(tmp, (uint8_t *)sc->snd_start + pos,
			    sc->snd_blksize);
		}
		{
			/* The core's virtio-snd tx message holds at most
			 * 8192-4 bytes (stream_id header); audio(4) blocks
			 * (e.g. 4800 frames = 19200 bytes) can be larger, so
			 * split each block into tx-sized chunks. */
			u_int off = 0;
			while (off < (u_int)sc->snd_blksize) {
				u_int chunk = (u_int)sc->snd_blksize - off;
				if (chunk > 8180)
					chunk = 8180;
				if (virtio_snd_pcm_write_inst(0, sc->snd_stream_id,
				    tmp + off, chunk) <= 0)
					break;
				off += chunk;
			}
		}
		mtx_enter(&audio_lock);
		if (sc->snd_intr != NULL)
			sc->snd_intr(sc->snd_intr_arg);
		mtx_leave(&audio_lock);
		pos += sc->snd_blksize;
		if (pos >= ring_bytes)
			pos = 0;
		frame_bytes = sc->snd_channels * sc->snd_bps;
		if (frame_bytes == 0 || sc->snd_rate == 0)
			frame_bytes = 4;
		if (sc->snd_rate == 0)
			sc->snd_rate = 48000;
		tsleep_nsec(&sc->snd_running, PWAIT, "evsnd",
		    (uint64_t)sc->snd_blksize * 1000000000ULL /
		    (frame_bytes * sc->snd_rate));
	}
	free(tmp, M_DEVBUF, 32768);
	sc->snd_done = 1;
	kthread_exit(0);
}

static int
evsnd_trigger_output(void *v, void *start, void *end, int blksize,
    void (*intr)(void *), void *arg, struct audio_params *param)
{
	struct evcore_softc *sc = v;
	u_int buffer_bytes;

	(void)param;
	sc->snd_start = start;
	sc->snd_end = end;
	sc->snd_blksize = blksize;
	sc->snd_intr = intr;
	sc->snd_intr_arg = arg;
	buffer_bytes = (u_int)((uint8_t *)end - (uint8_t *)start);
	if (sc->snd_proc == NULL) {
		if (kthread_create(evsnd_thread, sc, &sc->snd_proc, "evsnd") != 0)
			return (ENOMEM);
		printf("evcore: virtio-snd registered as audio(4) device\n");
	}
	(void)virtio_snd_pcm_setup_inst(0, sc->snd_stream_id, buffer_bytes,
	    (u_int)blksize, (u_int)sc->snd_channels, (u_int)sc->snd_fmt_code,
	    (u_int)sc->snd_rate_code);
	(void)virtio_snd_pcm_start_inst(0, sc->snd_stream_id, 1);
	sc->snd_running = 1;
	wakeup(&sc->snd_running);
	return (0);
}

static int
evsnd_trigger_input(void *v, void *start, void *end, int blksize,
    void (*intr)(void *), void *arg, struct audio_params *param)
{
	/* Playback-only device: accept the record trigger so the audio(4)
	 * framework can open/start the play stream (ausc.c/aucat opens with
	 * read+write); nothing writes into the record buffer. */
	(void)v; (void)start; (void)end; (void)blksize; (void)intr; (void)arg;
	(void)param;
	return (0);
}

static void evsnd_thread(void *arg);

static const struct audio_hw_if evsnd_hw_if = {
	.open = evsnd_open,
	.close = evsnd_close,
	.set_params = evsnd_set_params,
	.round_blocksize = evsnd_round_blocksize_dummy,
	.halt_output = evsnd_halt_output,
	.halt_input = evsnd_halt_input,
	.set_port = evsnd_set_port,
	.get_port = evsnd_get_port,
	.query_devinfo = evsnd_query_devinfo,
	.allocm = evsnd_allocm,
	.freem = evsnd_freem,
	.round_buffersize = evsnd_round_buffersize,
	.trigger_output = evsnd_trigger_output,
	.trigger_input = evsnd_trigger_input,
};

static int
evsnd_attach(struct evcore_softc *sc, struct BarMap *bars)
{
	uint32_t streams = 0;
	uint8_t dir = 0;
	uint32_t feats = 0, chmin = 0, chmax = 0;
	uint64_t formats = 0, rates = 0;
	u_int i;

	if (virtio_snd_init_pci_inst(0, &sc->hal, bars) != 0)
		return (-1);
	virtio_snd_counts_inst(0, NULL, &streams, NULL, NULL);
	sc->snd_stream_id = 0;
	sc->snd_have_stream = 0;
	for (i = 0; i < streams && i < 8; i++) {
		dir = 0;
		if (virtio_snd_pcm_info_inst(0, i, &dir, &feats, &formats, &rates,
		    (uint8_t *)&chmin, (uint8_t *)&chmax) == 0 && dir == 0) {
			sc->snd_stream_id = i;
			sc->snd_have_stream = 1;
			break;
		}
	}
	if (!sc->snd_have_stream) {
		virtio_snd_shutdown_inst(0);
		return (-1);
	}
	sc->snd_format = 5;
	sc->snd_rate = 48000;
	sc->snd_channels = 2;
	sc->snd_bps = 2;
	sc->snd_fmt_code = 5;
	sc->snd_rate_code = 7;
	sc->snd_stop = 0;
	sc->snd_done = 0;
	sc->snd_running = 0;
	return (0);
}

/* ---- polling kthread ---- */

static void
evcore_poll_thread(void *arg)
{
	struct evcore_softc *sc = arg;

	/* evcore attaches during autoconf, before mountroot() sets rootvnode. */
	while (rootvnode == NULL)
		tsleep_nsec(sc, PWAIT, "evroot", 10000000);
	while (!sc->stopped) {
		if (sc->rpc_evio) {
			(void)evio_channel_poll();
			(void)virtio_rpc_poll_evio();
		} else {
			virtio_serial_poll();
			(void)virtio_rpc_poll();
		}
		if (evcore_shutdown_mode >= 0) {
			delay(200000);
			prsignal(initprocess, SIGUSR1);
			delay(500000);
		}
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

static int
evcore_no_serial(struct evcore_softc *sc)
{
	int bus, dslot, func;
	int has_serial = 0;

	for (bus = 0; bus < 8 && !has_serial; bus++) {
		for (dslot = 0; dslot < 32 && !has_serial; dslot++) {
			for (func = 0; func < 8; func++) {
				pcitag_t tag = pci_make_tag(sc->sc_pa.pa_pc, bus, dslot, func);
				pcireg_t id = pci_conf_read(sc->sc_pa.pa_pc, tag, PCI_ID_REG);
				if (PCI_VENDOR(id) == PCI_VENDOR_QUMRANET &&
				    PCI_PRODUCT(id) == 0x1043) {
					has_serial = 1;
					break;
				}
				if (func == 0) {
					pcireg_t hdr = pci_conf_read(sc->sc_pa.pa_pc, tag, PCI_CLASS_REG);
					/* header type byte at 0x0e lives in CLASS_REG bits 16..23 */
					if (((hdr >> 16) & 0x80) == 0)
						break;
				}
			}
		}
	}
	return (!has_serial);
}

/* ---- PCI driver ---- */

static int
evcore_match(struct device *parent, void *match, void *aux)
{
	struct pci_attach_args *pa = aux;

	if (PCI_VENDOR(pa->pa_id) != PCI_VENDOR_QUMRANET)
		return (0);
	/*
	 * Claim every Qumranet/virtio function that evcore implements: the evio
	 * bus functions (0x1041 net, 0x1042 blk, 0x1043 serial, 0x1044 rng,
	 * 0x1045 balloon, 0x1050 gpu, 0x1052 input, 0x1059 snd, 0x106a
	 * evio-channel, 0x106b evio-shmem).  OpenBSD's native virtio drivers are
	 * NOT compiled into EASYFSMOD_MP (see build-in-openbsd.sh): all virtio
	 * devices go through evcore's own drivers (evio-blk/net/rng/balloon/
	 * input/gpu/snd + evio-channel/shmem).  The root disk is /dev/evio-blk0a.
	 */
	switch (PCI_PRODUCT(pa->pa_id)) {
	case 0x1000: /* transitional virtio-net (QEMU/ehyp default) */
	case 0x1041: case 0x1042: case 0x1043: case 0x1044: case 0x1045:
	case 0x1050: case 0x1052: case 0x1059: case 0x106a: case 0x106b:
		return (2);
	default:
		return (0);
	}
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
	sc->blk_inst = -1;
	sc->net_inst = -1;
	printf("vendor=%x device=%x\n", PCI_VENDOR(pa->pa_id),
	    PCI_PRODUCT(pa->pa_id));

	if (evcore_map_bars(sc) != 0)
		goto fail;
	if (evcore_alloc_dma(sc) != 0)
		goto fail;

	/* The core polls every virtio queue; mask MSI-X/MSI and disable INTx so
	 * the device cannot storm a shared legacy interrupt (the whole set of
	 * evcore functions on pc machine shares GSI 11 with uhci0, and a level
	 * assertion there parks the boot in uhci_intr1). */
	{
		pcireg_t cmd;
		int moff;

		cmd = pci_conf_read(pa->pa_pc, pa->pa_tag, PCI_COMMAND_STATUS_REG);
		cmd |= PCI_COMMAND_MASTER_ENABLE | PCI_COMMAND_MEM_ENABLE |
		    PCI_COMMAND_IO_ENABLE;
		cmd |= PCI_COMMAND_INTERRUPT_DISABLE;
		pci_conf_write(pa->pa_pc, pa->pa_tag, PCI_COMMAND_STATUS_REG, cmd);
		if (pci_get_capability(pa->pa_pc, pa->pa_tag, PCI_CAP_MSIX, &moff, NULL)) {
			pcireg_t ctl = pci_conf_read(pa->pa_pc, pa->pa_tag, moff & ~3);
			ctl |= 0x00004000 << ((moff & 3) * 8);
			ctl &= ~(0x00008000 << ((moff & 3) * 8));
			pci_conf_write(pa->pa_pc, pa->pa_tag, moff & ~3, ctl);
		}
		if (pci_get_capability(pa->pa_pc, pa->pa_tag, PCI_CAP_MSI, &moff, NULL)) {
			pcireg_t ctl = pci_conf_read(pa->pa_pc, pa->pa_tag, moff & ~3);
			ctl &= ~(0x0001 << ((moff & 3) * 8));
			pci_conf_write(pa->pa_pc, pa->pa_tag, moff & ~3, ctl);
		}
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

	if (PCI_PRODUCT(pa->pa_id) == 0x1042) {
		if (evio_blk_attach(sc, &bars) != 0)
			goto fail;
		sc->blk_mode = 1;
		return;
	}
	if (PCI_PRODUCT(pa->pa_id) == 0x1044) {
		struct EvRngTest t;

		ev_rng_selftest(&sc->hal, &bars, &t);
		if (t.init_rc != 0) {
			printf("evcore: virtio_rng_init_pci failed rc=%d\n", t.init_rc);
			goto fail;
		}
		printf("evcore: rng feats=0x%llx n1=%d n2=%d data=%02x%02x%02x%02x\n",
		    (unsigned long long)t.feats, t.n1, t.n2,
		    t.data[0], t.data[1], t.data[2], t.data[3]);
		printf(t.pass ? "evcore: RNG_TEST PASS\n" : "evcore: RNG_TEST FAIL\n");
		/* Re-init after the selftest shut the device down and feed the kernel
		 * entropy pool via enqueue_randomness(). */
		if (virtio_rng_init_pci_inst(0, &sc->hal, &bars) == 0) {
			uint8_t rnd[64];
			int n = virtio_rng_read_inst(0, rnd, sizeof(rnd));
			if (n > 0) {
				for (int i = 0; (i + 1) * (int)sizeof(u_int) <= n; i++) {
					u_int v;
					memcpy(&v, rnd + i * sizeof(u_int), sizeof(v));
					enqueue_randomness(v);
				}
				sc->rng_mode = 1;
				printf("evcore: virtio-rng enqueued %d bytes into rnd(4)\n", n);
				return;
			}
			virtio_rng_shutdown_inst(0);
		}
		return;
	}
	if (PCI_PRODUCT(pa->pa_id) == 0x1045) {
		struct EvBalloonTest t;

		ev_balloon_selftest(&sc->hal, &bars, &t);
		if (t.init_rc != 0) {
			printf("evcore: virtio_balloon_init_pci failed rc=%d\n", t.init_rc);
			goto fail;
		}
		printf("evcore: balloon feats=0x%llx num=%u inf=%d actual_inf=%u def=%d actual_def=%u\n",
		    (unsigned long long)t.feats, t.num_pages, t.inf_rc, t.actual_after_inf,
		    t.def_rc, t.actual_after_def);
		printf(t.pass ? "evcore: BALLOON_TEST PASS\n" : "evcore: BALLOON_TEST FAIL\n");
		if (virtio_balloon_init_pci(&sc->hal, &bars) == 0) {
			sc->balloon_mode = 1;
			kthread_create_deferred(evcore_balloon_start, sc);
		}
		return;
	}
	if (PCI_PRODUCT(pa->pa_id) == 0x1041 ||
	    PCI_PRODUCT(pa->pa_id) == 0x1000) {
		if (evio_net_attach(sc, &bars) != 0)
			goto fail;
		sc->net_mode = 1;
		return;
	}

	if (PCI_PRODUCT(pa->pa_id) == 0x1052) {
		struct EvInputTest t;

		ev_input_selftest(&sc->hal, &bars, &t);
		if (t.init_rc != 0) {
			printf("evcore: virtio_input_init_pci failed rc=%d\n", t.init_rc);
			goto fail;
		}
		printf("evcore: input name=\"%s\" has_key=%d feats=0x%llx\n",
		    t.name, t.has_key, (unsigned long long)t.feats);
		printf(t.pass ? "evcore: INPUT_TEST PASS\n" : "evcore: INPUT_TEST FAIL\n");
		sc->input_inst = virtio_input_alloc_inst();
		if (sc->input_inst >= 0 &&
		    virtio_input_init_pci_inst(sc->input_inst, &sc->hal, &bars) == 0) {
			sc->input_mode = 1;
			evcore_input_attach(sc);
			if (sc->input_mode)
				kthread_create_deferred(evcore_input_start, sc);
		}
		return;
	}
	if (PCI_PRODUCT(pa->pa_id) == 0x106a) {
		struct EvEvioTest t;

		if (evcore_no_serial(sc)) {
			rc = evio_channel_init_pci(&sc->hal, &bars);
			if (rc != 0) {
				printf("evcore: evio_channel_init_pci failed rc=%d\n", rc);
				goto fail;
			}
			rc = evio_channel_connect(1);
			for (i = 0; rc == 0 && i < 2000; i++) {
				(void)evio_channel_poll();
				if (evio_channel_state() == 2)
					break;
				delay(1000);
			}
			if (rc != 0 || evio_channel_state() != 2) {
				printf("evcore: evio-channel connect failed rc=%d state=%d\n",
				    rc, evio_channel_state());
				goto fail;
			}
			rc = virtio_rpc_init(&evcore_ops, (const uint8_t *)"openbsd",
			    (const uint8_t *)"fileos-openbsd-1");
			if (rc != 0) {
				printf("evcore: virtio_rpc_init failed rc=%d\n", rc);
				goto fail;
			}
			sc->rpc_evio = 1;
			sc->stopped = 0;
			sc->attached = 1;
			kthread_create_deferred(evcore_start_thread, sc);
			printf("evcore: EVRP RPC server running on evio-channel\n");
			return;
		}
		ev_evio_selftest(&sc->hal, &bars, &t);
		if (t.ch_init_rc != 0) {
			printf("evcore: evio_channel_init_pci failed rc=%d\n", t.ch_init_rc);
			goto fail;
		}
		printf("evcore: evio-channel state=%d send=%d recv=%d data=%.32s\n",
		    t.state, t.send_rc, t.recv_rc, t.data);
		printf(t.ch_pass ? "evcore: EVIO_CHANNEL_TEST PASS\n" : "evcore: EVIO_CHANNEL_TEST FAIL\n");
		sc->evio_mode = 1;
		return;
	}
	if (PCI_PRODUCT(pa->pa_id) == 0x1050) {
		struct EvioGpuTest t;

		ev_gpu_selftest(&sc->hal, &bars, &t);
		if (t.init_rc != 0) {
			printf("evcore: virtio_gpu_init_pci failed rc=%d\n", t.init_rc);
			goto fail;
		}
		printf("evcore: gpu disp=%ux%u fb=%ux%u flush=%d\n",
		    t.disp_w, t.disp_h, t.width, t.height, t.flush_rc);
		printf(t.pass ? "evcore: GPU_TEST PASS\n" : "evcore: GPU_TEST FAIL\n");
		sc->gpu_mode = 1;
		return;
	}
	if (PCI_PRODUCT(pa->pa_id) == 0x1059) {
		struct EvSndTest t;

		ev_snd_selftest(&sc->hal, &bars, &t);
		if (t.init_rc != 0) {
			printf("evcore: virtio_snd_init_pci failed rc=%d\n", t.init_rc);
			goto fail;
		}
		printf("evcore: snd streams=%u dir=%u setup=%d play=%d\n",
		    t.streams, t.direction, t.setup_rc, t.play_rc);
		printf(t.pass ? "evcore: SND_TEST PASS\n" : "evcore: SND_TEST FAIL\n");
		sc->snd_mode = 1;
		if (evsnd_attach(sc, &bars) == 0) {
			/* Attach the audio(4) child while evcore is still in
			 * autoconf: config_found_sm() attaches audio0 right
			 * here (it needs to happen before root is mounted). */
			audio_attach_mi(&evsnd_hw_if, sc, NULL, &sc->sc_dev);
			sc->snd_audio_attached = 1;
		}
		return;
	}
	if (PCI_PRODUCT(pa->pa_id) == 0x106b) {
		struct EvEvioTest t;

		if (evcore_no_serial(sc)) {
			/* evio-channel owns the shared dma_pool in RPC mode */
			sc->evio_mode = 1;
			return;
		}
		ev_evio_selftest(&sc->hal, &bars, &t);
		if (t.shm_init_rc != 0) {
			printf("evcore: evio_shmem_init_pci failed rc=%d\n", t.shm_init_rc);
			goto fail;
		}
		printf("evcore: evio-shmem base=%llx size=%llu notify=%d\n",
		    (unsigned long long)t.shm_base, (unsigned long long)t.shm_size, t.shm_notify_rc);
		printf(t.shm_pass ? "evcore: EVIO_SHMEM_TEST PASS\n" : "evcore: EVIO_SHMEM_TEST FAIL\n");
		sc->evio_mode = 1;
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
