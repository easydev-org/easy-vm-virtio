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
#include <sys/reboot.h>
#include <sys/systm.h>
#include <sys/random.h>
#include <dev/misc/evdev/evdev.h>
#include <dev/misc/evdev/input.h>
#include <dev/sound/pcm/sound.h>
#include <dev/sound/pcm/mixer.h>
#include "mixer_if.h"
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
#include <sys/imgact.h>
#include <sys/kern_syscall.h>
#include <sys/filedesc.h>
#include <sys/nlookup.h>
#include <sys/wait.h>
#include <sys/resource.h>
#include <sys/spinlock.h>
#include <sys/spinlock2.h>
#include <sys/namecache.h>
#include <sys/buf.h>
#include <sys/buf2.h>
#include <sys/disk.h>
#include <sys/devicestat.h>
#include <sys/serialize.h>
#include <sys/lock.h>
#include <sys/mbuf.h>
#include <sys/socket.h>
#include <sys/sockio.h>
#include <sys/stat.h>
#include <net/ethernet.h>
#include <net/if.h>
#include <net/if_arp.h>
#include <net/if_dl.h>
#include <net/if_types.h>
#include <net/if_media.h>
#include <net/vlan/if_vlan_var.h>
#include <net/vlan/if_vlan_ether.h>
#include <net/ifq_var.h>
#include <vm/vm.h>
#include <vm/vm_page.h>
#include <vm/vm_page2.h>


#include <bus/pci/pcivar.h>
#include <bus/pci/pcireg.h>

#include "bus_if.h"
#include "device_if.h"
#include "pci_if.h"

#include "evcore_abi.h"

/* ABI structs and externs come from evcore_abi.h. */

/* ---- device softc ---- */

#define EVCORE_BARS 6
#define EVCORE_DMA_SIZE (4 * 1024 * 1024)

static int evcore_no_serial;

static uint32_t
pci_cf8_read(int bus, int dslot, int func, int off)
{
	uint32_t addr = 0x80000000u | ((uint32_t)bus << 16) |
	    ((uint32_t)dslot << 11) | ((uint32_t)func << 8) | ((uint32_t)off & 0xfc);
	uint32_t v;

	__asm__ __volatile__("outl %0, %%dx" : : "a"(addr), "d"((uint16_t)0xcf8));
	__asm__ __volatile__("inl %%dx, %0" : "=a"(v) : "d"((uint16_t)0xcfc));
	return (v);
}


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
	int blk_mode;
	int rng_mode;
	int balloon_mode;
	int net_mode;
	int input_mode;
	int32_t input_inst;
	struct evdev_dev *evdev;
	volatile int input_stop;
	volatile int input_done;
	thread_t input_td;
	/* Native virtio-balloon */
#define EVBALLOON_MAX_PAGES 8192
	vm_page_t balloon_pages[EVBALLOON_MAX_PAGES];
	int balloon_npages;
	volatile int balloon_stop;
	volatile int balloon_done;
	thread_t balloon_td;
	int gpu_mode;
	int snd_mode;
	device_t snd_child;
	int evio_mode;
	int rpc_evio;
	int port;
	thread_t td;
	/* simple serialisation of the single poll thread vs detach */
	struct spinlock lock;
	struct lwkt_serialize slz;

	struct HalTable hal;

	/* Real virtio-blk disk (DragonFly disk_create / dev_ops) */
	struct disk blk_disk;
	struct lock blk_lk;
	int blk_inst;
	int blk_unit;
	/* Real virtio-net interface (ifnet) */
	struct ifnet *net_if;
	int net_inst;
	thread_t net_td;
	struct lwkt_serialize net_slz;
	volatile int net_stop;
	volatile int net_done;
	struct lock net_lk;
};


/* ---- HAL implementation ---- */

/* MMIO accessors come from evcore_abi.h. */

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
	kprintf("evcore: %s\n", buf);
}

/* ---- FileOpsTable over DragonFly VFS ---- */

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



/* ---- delete_file (VFS unlink/rmdir, recursive optional) ---- */

static int
ev_unlink_path(const char *p)
{
	struct nlookupdata nd;
	int error;

	error = nlookup_init(&nd, p, UIO_SYSSPACE, 0);
	if (error != 0)
		return (error);
	error = kern_unlink(&nd);
	nlookup_done(&nd);
	if (error == 0)
		return (0);
	error = nlookup_init(&nd, p, UIO_SYSSPACE, 0);
	if (error != 0)
		return (error);
	error = kern_rmdir(&nd);
	nlookup_done(&nd);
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
	list = kmalloc(4096, M_TEMP, M_WAITOK);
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
	kfree(list, M_TEMP);
	error = ev_unlink_path(p);
	return (error == 0 ? 0 : -error);
}

static int32_t
ops_delete_file(void *ctx, const uint8_t *path, size_t plen, uint8_t recursive)
{
	char p[512];

	(void)ctx;
	if (ev_path(path, plen, p, sizeof(p)) != 0)
		return (-EINVAL);
	return (ev_delete_rec(p, recursive != 0));
}

/* ---- process execution primitives (the job table lives in the Rust core) ---- */

#define EVPROC_MAX 16
#define EVSINK_CAP 65536

struct evsink {
	struct spinlock spin;
	char *buf;
	size_t len;
	int eof;
};

static int evsink_read(struct file *, struct uio *, struct ucred *, int);
static int evsink_write(struct file *, struct uio *, struct ucred *, int);
static int evsink_ioctl(struct file *, u_long, caddr_t, struct ucred *, struct sysmsg *);
static int evsink_kqfilter(struct file *, struct knote *);
static int evsink_stat(struct file *, struct stat *, struct ucred *);
static int evsink_close(struct file *);
static int evsink_shutdown(struct file *, int);

static struct fileops evsinkops = {
	.fo_read = evsink_read,
	.fo_write = evsink_write,
	.fo_ioctl = evsink_ioctl,
	.fo_kqfilter = evsink_kqfilter,
	.fo_stat = evsink_stat,
	.fo_close = evsink_close,
	.fo_shutdown = evsink_shutdown,
};

static int
evsink_ioctl(struct file *fp, u_long com, caddr_t data, struct ucred *cred,
    struct sysmsg *msg)
{
	(void)fp;
	(void)com;
	(void)data;
	(void)cred;
	(void)msg;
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
evsink_shutdown(struct file *fp, int how)
{
	(void)fp;
	(void)how;
	return (0);
}

static int
evsink_read(struct file *fp, struct uio *uio, struct ucred *cred, int flags)
{
	(void)fp;
	(void)uio;
	(void)cred;
	(void)flags;
	return (0);
}

static int
evsink_write(struct file *fp, struct uio *uio, struct ucred *cred, int flags)
{
	struct evsink *sk = fp->f_data;
	char tmp[512];

	(void)cred;
	(void)flags;
	while (uio->uio_resid > 0) {
		size_t n = uio->uio_resid;
		if (n > sizeof(tmp))
			n = sizeof(tmp);
		if (uiomove(tmp, n, uio) != 0)
			return (EFAULT);
		spin_lock(&sk->spin);
		if (sk->len < EVSINK_CAP) {
			size_t room = EVSINK_CAP - sk->len;
			if (n > room)
				n = room;
			memcpy(sk->buf + sk->len, tmp, n);
			sk->len += n;
		}
		spin_unlock(&sk->spin);
	}
	return (0);
}

static int
evsink_close(struct file *fp)
{
	struct evsink *sk = fp->f_data;

	if (sk != NULL) {
		spin_lock(&sk->spin);
		sk->eof = 1;
		spin_unlock(&sk->spin);
	}
	fp->f_ops = NULL;
	fp->f_data = NULL;
	return (0);
}

static int
evsink_stat(struct file *fp, struct stat *sb, struct ucred *cred)
{
	(void)fp;
	(void)cred;
	bzero(sb, sizeof(*sb));
	sb->st_mode = S_IFIFO | 0600;
	sb->st_nlink = 1;
	sb->st_blksize = 512;
	return (0);
}

static struct evsink *
evsink_alloc(void)
{
	struct evsink *sk;

	sk = kmalloc(sizeof(*sk), M_TEMP, M_WAITOK | M_ZERO);
	sk->buf = kmalloc(EVSINK_CAP, M_TEMP, M_WAITOK);
	spin_init(&sk->spin, "evsink");
	return (sk);
}

static void
evsink_free(struct evsink *sk)
{
	if (sk == NULL)
		return;
	kfree(sk->buf, M_TEMP);
	kfree(sk, M_TEMP);
}

/* Child-side: install an evsink on fd 1 (out) or 2 (err). */
static int
evsink_attach(struct proc *p, struct evsink *sk, int target)
{
	struct thread *td = curthread;
	struct file *fp;
	int fd, error;

	error = falloc(td->td_lwp, &fp, NULL);
	if (error != 0)
		return (error);
	fp->f_flag = FWRITE;
	fp->f_type = DTYPE_PIPE;
	fp->f_ops = &evsinkops;
	fp->f_data = sk;
	error = fdalloc(p, 0, &fd);
	if (error != 0) {
		fdrop(fp);
		return (error);
	}
	fsetfd(p->p_fd, fp, fd);
	fdrop(fp);
	if (fd != target) {
		int src = fd, dst = target;
		error = kern_dup(DUP_FIXED, src, dst, &dst);
		(void)kern_close(src);
		if (error != 0)
			return (error);
	}
	return (0);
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
		kfree(sa->shell, M_TEMP);
	if (sa->cwd != NULL)
		kfree(sa->cwd, M_TEMP);
	for (i = 0; i < 17; i++) {
		if (sa->argv[i] != NULL)
			kfree(sa->argv[i], M_TEMP);
		if (sa->env[i] != NULL)
			kfree(sa->env[i], M_TEMP);
	}
	kfree(sa, M_TEMP);
}

static char *
evstrdup(const uint8_t *p, size_t len)
{
	char *r;

	r = kmalloc(len + 1, M_TEMP, M_WAITOK);
	if (len > 0)
		memcpy(r, p, len);
	r[len] = 0;
	return (r);
}

static void
evproc_child(void *arg, struct trapframe *frame)
{
	struct evspawn_args *sa = arg;
	struct proc *p = curproc;
	struct lwp *lp = curthread->td_lwp;
	struct nlookupdata nd;
	struct image_args ia;
	char *eargv[20];
	char *eenv[17];
	char *fname, *buf, *dp;
	size_t total;
	int eargc, envc, i, fd, error;

	(void)frame;

	/* Give the child a proper root/cwd (it is forked from a kernel thread). */
	if (rootvnode != NULL) {
		p->p_fd->fd_cdir = rootvnode;
		vref(p->p_fd->fd_cdir);
		p->p_fd->fd_rdir = rootvnode;
		vref(p->p_fd->fd_rdir);
		cache_copy(&rootnch, &p->p_fd->fd_ncdir);
		cache_copy(&rootnch, &p->p_fd->fd_nrdir);
	}
	/* stdin <- /dev/null */
	if (nlookup_init(&nd, "/dev/null", UIO_SYSSPACE, 0) == 0) {
		error = kern_open(&nd, O_RDONLY, 0, &fd);
		nlookup_done(&nd);
		if (error == 0) {
			if (fd != 0) {
				int rfd = 0;
				(void)kern_dup(DUP_FIXED, fd, 0, &rfd);
				(void)kern_close(fd);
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
		if (nlookup_init(&nd, sa->cwd, UIO_SYSSPACE, 0) == 0) {
			(void)kern_chdir(&nd);
			nlookup_done(&nd);
		}
	}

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

	total = 0;
	for (i = 0; i < eargc; i++)
		total += strlen(eargv[i]) + 1;
	for (i = 0; i < envc; i++)
		total += strlen(eenv[i]) + 1;
	buf = kmalloc(total + 16, M_TEMP, M_WAITOK);
	fname = evstrdup((const uint8_t *)eargv[0], strlen(eargv[0]));

	memset(&ia, 0, sizeof(ia));
	ia.buf = buf;
	ia.begin_argv = buf;
	ia.endp = buf;
	ia.space = ARG_MAX;
	ia.fname = fname;
	dp = buf;
	for (i = 0; i < eargc; i++) {
		size_t len = strlen(eargv[i]) + 1;
		memcpy(dp, eargv[i], len);
		dp += len;
		ia.space -= len;
		ia.argc++;
	}
	ia.begin_envv = dp;
	for (i = 0; i < envc; i++) {
		size_t len = strlen(eenv[i]) + 1;
		memcpy(dp, eenv[i], len);
		dp += len;
		ia.space -= len;
		ia.envc++;
	}
	ia.endp = dp;

	error = nlookup_init(&nd, fname, UIO_SYSSPACE, NLC_FOLLOW);
	if (error == 0) {
		error = kern_execve(&nd, NULL, 0, &ia);
		nlookup_done(&nd);
	}
	kfree(buf, M_TEMP);
	kfree(fname, M_TEMP);
	evproc_free_args(sa);
	if (error == 0) {
		/* Success: return through fork_trampoline into user mode. */
		p->p_usched->acquire_curproc(lp);
		return;
	}
fail:
	evproc_free_args(sa);
	exit1(W_EXITCODE(127, 0));
}

static int32_t
ops_proc_spawn(void *ctx, const uint8_t *shell, size_t shell_len,
    const struct EvrpStr *argv, size_t argc, const uint8_t *cwd, size_t cwd_len,
    const struct EvrpStr *env, size_t envc, uint32_t timeout_sec, uint64_t *out_pid)
{
	struct lwp *lp = curthread->td_lwp;
	struct evspawn_args *sa;
	struct proc *p2;
	struct lwp *lp2;
	int error, i, slot = -1;

	(void)ctx;
	(void)timeout_sec;
	for (i = 0; i < EVPROC_MAX; i++)
		if (!evprocs[i].used) { slot = i; break; }
	if (slot < 0)
		return (-ENOMEM);
	if (argc > 16 || envc > 16)
		return (-E2BIG);
	sa = kmalloc(sizeof(*sa), M_TEMP, M_WAITOK | M_ZERO);
	if (shell_len > 0)
		sa->shell = evstrdup(shell, shell_len);
	if (cwd_len > 0)
		sa->cwd = evstrdup(cwd, cwd_len);
	for (i = 0; i < (int)argc; i++)
		sa->argv[i] = evstrdup(argv[i].p, argv[i].len);
	sa->argv[argc] = NULL;
	sa->argc = (int)argc;
	for (i = 0; i < (int)envc; i++)
		sa->env[i] = evstrdup(env[i].p, env[i].len);
	sa->env[envc] = NULL;
	sa->envc = (int)envc;
	sa->out = evsink_alloc();
	sa->err = evsink_alloc();

	error = fork1(lp, RFFDG | RFPROC, &p2);
	if (error != 0) {
		evsink_free(sa->out);
		evsink_free(sa->err);
		evproc_free_args(sa);
		return (-error);
	}
	/*
	 * Children forked from a kernel thread inherit the parent's p_sysent
	 * (null_sysvec).  kern_execve uses p_sysent->sv_fixup to build the ELF
	 * auxv stack layout; without the native ELF sysentvec, sv_fixup is
	 * skipped and the execed program starts with a broken stack (crashes at
	 * rip 0).  Adopt the sysentvec of the first user process (init).
	 */
	if (initproc != NULL && initproc->p_sysent != NULL)
		p2->p_sysent = initproc->p_sysent;
	p2->p_flags &= ~P_SYSTEM;
	/*
	 * The evcore kthread is forked from proc0, which has no reaper
	 * (p_reaper == NULL).  A user process without a reaper panics in
	 * exit1() when it has children (reaper_get() returns NULL and
	 * &reproc->p_token is dereferenced).  Adopt init's reaper.
	 */
	if (p2->p_reaper == NULL && initproc != NULL &&
	    initproc->p_reaper != NULL) {
		reaper_hold(initproc->p_reaper);
		p2->p_reaper = initproc->p_reaper;
	}
	lp2 = ONLY_LWP_IN_PROC(p2);
	cpu_set_fork_handler(lp2,
	    (void (*)(void *, struct trapframe *))evproc_child, sa);
	PHOLD(p2);
	start_forked_proc(lp, p2);
	PRELE(p2);

	evprocs[slot].used = 1;
	evprocs[slot].pid = p2->p_pid;
	evprocs[slot].out = sa->out;
	evprocs[slot].err = sa->err;
	evprocs[slot].reaped = 0;
	evprocs[slot].code = 0;
	evprocs[slot].sig = 0;
	*out_pid = (uint64_t)p2->p_pid;
	return (0);
}

static size_t
evsink_drain(struct evsink *sk, uint8_t *out, size_t cap, int *eof)
{
	size_t n;

	if (sk == NULL) {
		*eof = 1;
		return (0);
	}
	spin_lock(&sk->spin);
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
	spin_unlock(&sk->spin);
	return (n);
}

static int32_t
ops_proc_poll(void *ctx, uint64_t pid, uint8_t *out, size_t outcap, size_t *outlen,
    uint8_t *err, size_t errcap, size_t *errlen, uint8_t *exited,
    int32_t *code, int32_t *sig)
{
	struct evproc *pr;
	struct __wrusage wru;
	int status, error, res, oeof, eeof;

	(void)ctx;
	pr = evproc_find((int)pid);
	if (pr == NULL) {
		return (-ESRCH);
	}
	*outlen = evsink_drain(pr->out, out, outcap, &oeof);
	*errlen = evsink_drain(pr->err, err, errcap, &eeof);

	if (!pr->reaped) {
		status = 0;
		res = 0;
		memset(&wru, 0, sizeof(wru));
		error = kern_wait(P_PID, (id_t)pid, &status,
		    WEXITED | WNOHANG, &wru, NULL, &res);
		if (error == 0 && res != 0) {
			pr->reaped = 1;
			if (WIFEXITED(status)) {
				pr->code = WEXITSTATUS(status);
				pr->sig = 0;
			} else if (WIFSIGNALED(status)) {
				pr->code = -1;
				pr->sig = WTERMSIG(status);
			}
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
	return (0);
}

static int32_t
ops_proc_kill(void *ctx, uint64_t pid)
{
	int error;

	(void)ctx;
	error = kern_kill(SIGKILL, (pid_t)pid, -1);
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


/* ---- real virtio-blk block device (DragonFly disk_create / dev_ops) ---- */

static int evio_blk_next_unit;
static struct evcore_softc *evio_blk_by_unit[16];

static struct evcore_softc *
evio_blk_sc(cdev_t dev)
{
	int u = dkunit(dev);

	if (u >= 0 && u < (int)nitems(evio_blk_by_unit))
		return (evio_blk_by_unit[u]);
	return (NULL);
}

static int
evio_blk_open(struct dev_open_args *ap)
{
	cdev_t dev = ap->a_head.a_dev;
	struct evcore_softc *sc = evio_blk_sc(dev);

	if (sc == NULL || sc->blk_inst < 0)
		return (ENXIO);
	return (0);
}

static int
evio_blk_close(struct dev_close_args *ap)
{
	(void)ap;
	return (0);
}

static int
evio_blk_ioctl(struct dev_ioctl_args *ap)
{
	return (ENOTTY);
}

static int
evio_blk_strategy(struct dev_strategy_args *ap)
{
	cdev_t dev = ap->a_head.a_dev;
	struct bio *bio = ap->a_bio;
	struct buf *bp = bio->bio_buf;
	struct evcore_softc *sc = evio_blk_sc(dev);
	int rc;

	if (sc == NULL || sc->blk_inst < 0) {
		bp->b_resid = bp->b_bcount;
		bp->b_error = ENXIO;
		bp->b_flags |= B_ERROR;
		biodone(bio);
		return (0);
	}
	bkvasync(bp);
	rc = 0;
	lockmgr(&sc->blk_lk, LK_EXCLUSIVE);
	switch (bp->b_cmd) {
	case BUF_CMD_READ:
		rc = virtio_blk_read_inst(sc->blk_inst,
		    (uint64_t)bio->bio_offset / 512, (uint8_t *)bp->b_data,
		    (size_t)bp->b_bcount);
		if (rc == (int)bp->b_bcount)
			rc = 0;
		break;
	case BUF_CMD_WRITE:
		rc = virtio_blk_write_inst(sc->blk_inst,
		    (uint64_t)bio->bio_offset / 512, (const uint8_t *)bp->b_data,
		    (size_t)bp->b_bcount);
		if (rc == (int)bp->b_bcount)
			rc = 0;
		break;
	case BUF_CMD_FLUSH:
		rc = virtio_blk_flush_inst(sc->blk_inst);
		if (rc >= 0)
			rc = 0;
		break;
	case BUF_CMD_FREEBLKS:
		rc = 0;
		break;
	default:
		rc = -EOPNOTSUPP;
		break;
	}
	lockmgr(&sc->blk_lk, LK_RELEASE);
	if (rc != 0) {
		bp->b_resid = bp->b_bcount;
		bp->b_error = (rc < 0) ? -rc : rc;
		bp->b_flags |= B_ERROR;
	} else {
		bp->b_resid = 0;
		bp->b_error = 0;
	}
	biodone(bio);
	return (0);
}

static struct dev_ops evio_blk_ops = {
	{ "evio-blk", 0, D_DISK | D_MPSAFE | D_TRACKCLOSE },
	.d_open = evio_blk_open,
	.d_close = evio_blk_close,
	.d_read = physread,
	.d_write = physwrite,
	.d_ioctl = evio_blk_ioctl,
	.d_strategy = evio_blk_strategy,
};

static int
evio_blk_attach(struct evcore_softc *sc, struct BarMap *bars)
{
	struct disk_info info;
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
	lockinit(&sc->blk_lk, "evio-blk", 0, 0);
	sc->blk_unit = evio_blk_next_unit++;
	bzero(&info, sizeof(info));
	info.d_media_blksize = bs;
	info.d_media_blocks = cap;
	info.d_secpertrack = 63;
	info.d_nheads = 16;
	info.d_secpercyl = info.d_secpertrack * info.d_nheads;
	info.d_ncylinders = (u_int)(info.d_media_blocks / info.d_secpercyl);
	info.d_dsflags = DSO_MBRQUIET;
	if (sc->blk_unit >= 0 && sc->blk_unit < (int)nitems(evio_blk_by_unit))
		evio_blk_by_unit[sc->blk_unit] = sc;
	disk_create(sc->blk_unit, &sc->blk_disk, &evio_blk_ops);
	sc->blk_disk.d_info = info;
	sc->blk_disk.d_info.d_media_blksize = bs;
	disk_setdiskinfo(&sc->blk_disk, &info);
	disk_setdisktype(&sc->blk_disk, "virtio");
	device_printf(sc->dev, "virtio-blk /dev/evio-blk%u cap=%ju bs=%u inst=%d\n",
	    sc->blk_unit, (uintmax_t)cap, bs, inst);
	return (0);
}

static void
evio_blk_detach(struct evcore_softc *sc)
{
	if (sc->blk_inst >= 0) {
		virtio_blk_shutdown_inst(sc->blk_inst);
		sc->blk_inst = -1;
	}
}

/* ---- real virtio-net network interface (ifnet) ---- */

static int evio_net_next_unit;

static int
evio_net_tx_one(struct evcore_softc *sc, const uint8_t *frame, size_t len)
{
	int rc;

	lockmgr(&sc->net_lk, LK_EXCLUSIVE);
	rc = virtio_net_tx_inst(sc->net_inst, frame, len);
	lockmgr(&sc->net_lk, LK_RELEASE);
	return (rc);
}

static void
evio_net_start(struct ifnet *ifp, struct ifaltq_subque *ifsq)
{
	struct evcore_softc *sc = ifp->if_softc;

	ASSERT_ALTQ_SQ_DEFAULT(ifp, ifsq);
	if ((ifp->if_flags & IFF_RUNNING) == 0 || sc == NULL || sc->net_inst < 0)
		return;
	while (!ifsq_is_empty(ifsq)) {
		struct mbuf *m = ifsq_dequeue(ifsq);
		uint8_t pad[ETHER_MIN_LEN];
		const uint8_t *frame;
		int len, rc;

		if (m == NULL)
			break;
		if (m->m_pkthdr.len < ETHER_HDR_LEN) {
			ifp->if_oerrors++;
			m_freem(m);
			continue;
		}
		len = m->m_pkthdr.len;
		if (len < ETHER_MIN_LEN) {
			bzero(pad, sizeof(pad));
			m_copydata(m, 0, len, (caddr_t)pad);
			frame = pad;
			len = ETHER_MIN_LEN;
		} else {
			if (m->m_next != NULL) {
				m = m_defrag(m, M_NOWAIT);
				if (m == NULL) {
					ifp->if_oerrors++;
					continue;
				}
			}
			frame = (const uint8_t *)mtod(m, void *);
		}
		rc = evio_net_tx_one(sc, frame, len);
		if (rc < 0) {
			ifp->if_oerrors++;
		} else {
			ifp->if_opackets++;
			ifp->if_obytes += len;
		}
		m_freem(m);
	}
}

static int
evio_net_ioctl(struct ifnet *ifp, u_long cmd, caddr_t data, struct ucred *cr)
{
	(void)cr;
	switch (cmd) {
	case SIOCSIFFLAGS:
		if ((ifp->if_flags & IFF_UP) != 0) {
			if ((ifp->if_flags & IFF_RUNNING) == 0) {
				ifp->if_flags |= IFF_RUNNING;
				if_link_state_change(ifp);
			}
		} else {
			ifp->if_flags &= ~IFF_RUNNING;
		}
		return (0);
	default:
		return (ether_ioctl(ifp, cmd, data));
	}
}

static void
evio_net_init(void *arg)
{
	struct ifnet *ifp = arg;

	ifp->if_flags |= IFF_RUNNING;
	if_link_state_change(ifp);
}

static void
evio_net_thread(void *arg)
{
	struct evcore_softc *sc = arg;
	uint8_t *buf;

	buf = kmalloc(2048, M_TEMP, M_WAITOK);
	while (!sc->net_stop) {
		struct ifnet *ifp = sc->net_if;
		int n, up;

		if (ifp != NULL && (ifp->if_flags & IFF_RUNNING) != 0) {
			for (;;) {
				struct mbuf *m;

				lockmgr(&sc->net_lk, LK_EXCLUSIVE);
				n = virtio_net_rx_inst(sc->net_inst, buf, 2048);
				lockmgr(&sc->net_lk, LK_RELEASE);
				if (n <= 0)
					break;
				if (n > MCLBYTES) {
					ifp->if_iqdrops++;
					continue;
				}
				m = m_getcl(M_NOWAIT, MT_DATA, M_PKTHDR);
				if (m == NULL) {
					ifp->if_iqdrops++;
					continue;
				}
				m_copyback(m, 0, n, (caddr_t)buf);
				m->m_pkthdr.len = n;
				m->m_len = n;
				m->m_pkthdr.rcvif = ifp;
				ifp->if_ipackets++;
				ifp->if_ibytes += n;
				ifnet_serialize_all(ifp);
				ifp->if_input(ifp, m, NULL, mycpu->gd_cpuid);
				ifnet_deserialize_all(ifp);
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
		tsleep(sc, 0, "evio-net", 1);
	}
	kfree(buf, M_TEMP);
	sc->net_done = 1;
	kthread_exit();
}

static void
evbal_balloon_thread(void *arg)
{
	struct evcore_softc *sc = arg;

	while (!sc->balloon_stop) {
		uint32_t target;

		(void)virtio_balloon_config_actual();
		target = virtio_balloon_num_pages();
		while (virtio_balloon_actual() < target &&
		    sc->balloon_npages < EVBALLOON_MAX_PAGES) {
			vm_page_t m = vm_page_alloczwq(0, VM_ALLOC_NORMAL | VM_ALLOC_ZERO |
			    VM_ALLOC_RETRY);
			uint32_t pfn;

			if (m == NULL)
				break;
			pfn = (uint32_t)(VM_PAGE_TO_PHYS(m) >> PAGE_SHIFT);
			if (virtio_balloon_inflate(&pfn, 1) != 1) {
				vm_page_freezwq(m);
				break;
			}
			sc->balloon_pages[sc->balloon_npages++] = m;
		}
		while (virtio_balloon_actual() > target && sc->balloon_npages > 0) {
			vm_page_t m = sc->balloon_pages[sc->balloon_npages - 1];
			uint32_t pfn = (uint32_t)(VM_PAGE_TO_PHYS(m) >> PAGE_SHIFT);

			if (virtio_balloon_deflate(&pfn, 1) != 1)
				break;
			sc->balloon_npages--;
			vm_page_freezwq(m);
		}
		tsleep(sc, 0, "evballoon", 10);
	}
	sc->balloon_done = 1;
	kthread_exit();
}

static void
evinput_thread(void *arg)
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
			tsleep(sc, 0, "evinput", 1);
		}
	}
	sc->input_done = 1;
	kthread_exit();
}

static int
evio_net_attach(struct evcore_softc *sc, struct BarMap *bars)
{
	struct ifnet *ifp;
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
	lockinit(&sc->net_lk, "evio-net", 0, 0);
	lwkt_serialize_init(&sc->net_slz);
	ifp = if_alloc(IFT_ETHER);
	if (ifp == NULL) {
		virtio_net_shutdown_inst(inst);
		sc->net_inst = -1;
		return (ENOMEM);
	}
	sc->net_if = ifp;
	ifp->if_softc = sc;
	if_initname(ifp, "evio-net", evio_net_next_unit++);
	ifp->if_flags = IFF_BROADCAST | IFF_SIMPLEX | IFF_MULTICAST;
	ifp->if_init = evio_net_init;
	ifp->if_start = evio_net_start;
	ifp->if_ioctl = evio_net_ioctl;
	ifp->if_serializer = &sc->net_slz;
	ifq_set_maxlen(&ifp->if_snd, 64);
	ifq_set_ready(&ifp->if_snd);
	ether_ifattach(ifp, mac, NULL);
	ifp->if_link_state = virtio_net_link_up_inst(inst) ?
	    LINK_STATE_UP : LINK_STATE_DOWN;
	sc->net_stop = 0;
	sc->net_done = 0;
	rc = kthread_create(evio_net_thread, sc, &sc->net_td, "evio-net");
	if (rc != 0) {
		device_printf(sc->dev, "kthread_create(evio-net) failed %d\n", rc);
		ether_ifdetach(ifp);
		if_free(ifp);
		sc->net_if = NULL;
		virtio_net_shutdown_inst(inst);
		sc->net_inst = -1;
		return (rc);
	}
	device_printf(sc->dev, "virtio-net %s mac=%02x:%02x:%02x:%02x:%02x:%02x inst=%d\n",
	    ifp->if_xname, mac[0], mac[1], mac[2], mac[3], mac[4], mac[5], inst);
	return (0);
}

static void
evio_net_detach(struct evcore_softc *sc)
{
	int i;

	sc->net_stop = 1;
	for (i = 0; i < 200 && !sc->net_done && sc->net_td != NULL; i++)
		tsleep(sc, 0, "evio-netw", 1);
	if (sc->net_if != NULL) {
		ether_ifdetach(sc->net_if);
		if_free(sc->net_if);
		sc->net_if = NULL;
	}
	if (sc->net_inst >= 0) {
		virtio_net_shutdown_inst(sc->net_inst);
		sc->net_inst = -1;
	}
}

/* ---- polling process ----
 *
 * The RPC server and the process primitives run in a real kernel process (forked from proc0
 * like init) rather than a pure LWKT thread, so curproc/curthread->td_lwp exist for fork1,
 * kern_wait, kern_execve and VFS lookups.  stdout/stderr capture uses in-kernel sink fileops
 * rather than pipes, so a chatty child can never block on a full pipe.
 */

static void
evcore_poll_thread(void *arg)
{
	struct evcore_softc *sc = arg;

	while (!sc->stopped) {
		if (sc->rpc_evio) {
			(void)evio_channel_poll();
			(void)virtio_rpc_poll_evio();
		} else {
			virtio_serial_poll();
			(void)virtio_rpc_poll();
		}
		if (evcore_shutdown_mode >= 0) {
			DELAY(200000);
			if (evcore_shutdown_mode == 2)
				shutdown_nice(RB_AUTOBOOT);
			else if (evcore_shutdown_mode == 1)
				shutdown_nice(RB_HALT);
			else
				shutdown_nice(RB_POWEROFF);
			evcore_shutdown_mode = -1;
		}
		tsleep(sc, 0, "evcore", 1);
	}
}

static void
evcore_proc_entry(void *arg, struct trapframe *frame)
{
	struct evcore_softc *sc = arg;
	struct proc *p = curproc;

	(void)frame;
	/* Give the poll process a proper root/cwd (proc0's fd table is empty).
	 * When evcore is built into the kernel the EVRP thread starts during
	 * autoconfiguration, before mountroot; wait until rootvnode exists or the
	 * first namei() in the EVRP handler would dereference a NULL cwd. */
	while (rootvnode == NULL)
		tsleep(&rootvnode, 0, "evroot", hz / 10 + 1);
	p->p_fd->fd_cdir = rootvnode;
	vref(p->p_fd->fd_cdir);
	p->p_fd->fd_rdir = rootvnode;
	vref(p->p_fd->fd_rdir);
	cache_copy(&rootnch, &p->p_fd->fd_ncdir);
	cache_copy(&rootnch, &p->p_fd->fd_nrdir);
	strlcpy(p->p_comm, "evcore", sizeof(p->p_comm));
	p->p_usched->acquire_curproc(ONLY_LWP_IN_PROC(p));
	evcore_poll_thread(sc);
	exit1(0);
}

static int
evcore_start_thread(struct evcore_softc *sc)
{
	struct proc *p;
	struct lwp *lp;
	int error;

	error = fork1(&lwp0, RFFDG | RFPROC, &p);
	if (error != 0)
		return (error);
	p->p_flags |= P_SYSTEM;
	p->p_sigacts->ps_flag &= ~(PS_NOCLDWAIT | PS_CLDSIGIGN);
	lp = ONLY_LWP_IN_PROC(p);
	cpu_set_fork_handler(lp,
	    (void (*)(void *, struct trapframe *))evcore_proc_entry, sc);
	PHOLD(p);
	start_forked_proc(&lwp0, p);
	PRELE(p);
	sc->td = lp->lwp_thread;
	return (0);
}

/* ---- PCI driver ---- */

static int
evcore_probe(device_t dev)
{
	if (pci_get_vendor(dev) != 0x1af4)
		return (ENXIO);
	if ((pci_get_device(dev) < 0x1040 && pci_get_device(dev) != 0x1000) ||
	    pci_get_device(dev) > 0x107f)
		return (ENXIO);
	/*
	 * A virtio-serial function (0x1043) means the normal serial EVRP path; without one
	 * the evio-channel carries EVRP.  The kernel boot environment variable
	 * `evcore_rpc_evio=1` (set in loader.conf) forces the evio path.
	 */
	if (pci_get_device(dev) == 0x106a || pci_get_device(dev) == 0x106b) {
		/*
		 * A virtio-serial function (1af4:1043) means the normal serial EVRP path;
		 * without one the evio-channel carries EVRP.  Scan PCI config space via
		 * CF8/CFC so the answer does not depend on probe order or boot env.
		 */
		evcore_no_serial = 1;
		for (int bus = 0; bus < 8 && evcore_no_serial; bus++) {
			for (int dslot = 0; dslot < 32 && evcore_no_serial; dslot++) {
				uint32_t id = pci_cf8_read(bus, dslot, 0, 0);
				if ((id & 0xffff) == 0x1af4 &&
				    ((id >> 16) & 0xffff) == 0x1043) {
					evcore_no_serial = 0;
					break;
				}
				uint32_t hdr = pci_cf8_read(bus, dslot, 0, 0x0c);
				if ((hdr & 0x800000) != 0) {
					for (int func = 1; func < 8; func++) {
						id = pci_cf8_read(bus, dslot, func, 0);
						if ((id & 0xffff) == 0x1af4 &&
						    ((id >> 16) & 0xffff) == 0x1043) {
							evcore_no_serial = 0;
							break;
						}
					}
				}
			}
		}
	}
	if (pci_get_device(dev) == 0x1042)
		device_set_desc(dev, "Easy Hypervisor Rust core virtio-blk");
	else if (pci_get_device(dev) == 0x1044)
		device_set_desc(dev, "Easy Hypervisor Rust core virtio-rng");
	else if (pci_get_device(dev) == 0x1045)
		device_set_desc(dev, "Easy Hypervisor Rust core virtio-balloon");
	else if (pci_get_device(dev) == 0x1041 || pci_get_device(dev) == 0x1000)
		device_set_desc(dev, "Easy Hypervisor Rust core virtio-net");
	else if (pci_get_device(dev) == 0x1052)
		device_set_desc(dev, "Easy Hypervisor Rust core virtio-input");
	else if (pci_get_device(dev) == 0x1050)
		device_set_desc(dev, "Easy Hypervisor Rust core virtio-gpu");
	else if (pci_get_device(dev) == 0x1059)
		device_set_desc(dev, "Easy Hypervisor Rust core virtio-snd");
	else if (pci_get_device(dev) == 0x106a)
		device_set_desc(dev, "Easy Hypervisor Rust core evio-channel");
	else if (pci_get_device(dev) == 0x106b)
		device_set_desc(dev, "Easy Hypervisor Rust core evio-shmem");
	else
		device_set_desc(dev, "Easy Hypervisor Rust core virtio-serial");
	/* Modern virtio-gpu exposes a VGA-compatible class 0x030000 device; beat vgapci. */
	return (BUS_PROBE_SPECIFIC);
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

/* ---- native virtio-snd -> sound(4) PCM ---- */

struct evcore_snd_softc;

struct evsnd_chan {
	struct evcore_snd_softc *ssc;
	struct pcm_channel *chan;
	struct snd_dbuf *buf;
	uint32_t ptr;
	int run;
};

struct evcore_snd_softc {
	struct evcore_softc *parent;
	struct evsnd_chan chan;
	uint32_t cap_fmts[2];
	struct pcmchan_caps caps;
	struct lock vio_lk;
	thread_t td;
	uint8_t *tmp;
	int stream_id;
	volatile int stop;
	volatile int done;
};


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

static void
evsnd_thread(void *arg)
{
	struct evcore_snd_softc *ssc = arg;
	struct evsnd_chan *ch = &ssc->chan;
	int ticks;

	while (!ssc->stop) {
		if (ssc->chan.run && ssc->chan.buf != NULL &&
		    sndbuf_getready(ssc->chan.buf) >= 4) {
			uint32_t ready, n, align;

			CHN_LOCK(ch->chan);
			ready = sndbuf_getready(ch->buf);
			n = min(ready, sndbuf_getblksz(ch->buf));
			align = sndbuf_getalign(ch->buf);
			if (align == 0)
				align = 4;
			n -= n % align;
			if (n > 0 && n <= 32768)
				memcpy(ssc->tmp, sndbuf_getbufofs(ch->buf,
				    sndbuf_getreadyptr(ch->buf)), n);
			CHN_UNLOCK(ch->chan);
			if (n > 0 && n <= 32768) {
				lockmgr(&ssc->vio_lk, LK_EXCLUSIVE);
				(void)virtio_snd_pcm_write_inst(0, ssc->stream_id,
				    ssc->tmp, n);
				lockmgr(&ssc->vio_lk, LK_RELEASE);
				ch->ptr = (ch->ptr + n) % ch->buf->bufsize;
				chn_intr(ch->chan);
			}
		}
		ticks = 1;
		tsleep(ssc, 0, "evsnd", ticks);
	}
	ssc->done = 1;
	kthread_exit();
}

static int
evsnd_chan_free(kobj_t obj, void *data)
{
	struct evsnd_chan *ch = data;

	(void)obj;
	if (ch->buf != NULL && ch->buf->buf != NULL) {
		kfree(ch->buf->buf, M_DEVBUF);
		ch->buf->buf = NULL;
	}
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

	(void)obj; (void)dir;
	ch->ssc = ssc;
	ch->chan = c;
	ch->buf = b;
	bufsz = pcm_getbuffersize(c->dev, 2048, 4096, 65536);
	buf = kmalloc(bufsz, M_DEVBUF, M_WAITOK | M_ZERO);
	if (sndbuf_setup(b, buf, bufsz) != 0) {
		kfree(buf, M_DEVBUF);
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
	for (i = 0; ch->ssc->cap_fmts[i]; i++)
		if (format == ch->ssc->cap_fmts[i])
			return (0);
	return (EINVAL);
}

static uint32_t
evsnd_chan_setspeed(kobj_t obj, void *data, uint32_t speed)
{
	struct evsnd_chan *ch = data;

	(void)obj;
	RANGE(speed, ch->ssc->caps.minspeed, ch->ssc->caps.maxspeed);
	return (speed);
}

static uint32_t
evsnd_chan_setblocksize(kobj_t obj, void *data, uint32_t blocksize)
{
	struct evsnd_chan *ch = data;

	(void)obj; (void)blocksize;
	return (sndbuf_getblksz(ch->buf));
}

static int
evsnd_chan_trigger(kobj_t obj, void *data, int go)
{
	struct evsnd_chan *ch = data;
	struct evcore_snd_softc *ssc = ch->ssc;
	int rc = 0;

	(void)obj;
	switch (go) {
	case PCMTRIG_START: {
		uint32_t rate = sndbuf_getspd(ch->buf) ?
		    sndbuf_getspd(ch->buf) : 48000;

		ch->ptr = 0;
		ch->run = 1;
		if (ssc->td == NULL) {
			if (kthread_create(evsnd_thread, ssc, &ssc->td,
			    "evsnd") != 0)
				return (ENOMEM);
		}
		lockmgr(&ssc->vio_lk, LK_EXCLUSIVE);
		rc = virtio_snd_pcm_setup_inst(0, ssc->stream_id,
		    sndbuf_getsize(ch->buf), sndbuf_getblksz(ch->buf),
		    2, 5 /* S16 */, evsnd_rate_code(rate));
		if (rc == 0)
			rc = virtio_snd_pcm_start_inst(0, ssc->stream_id, 1);
		lockmgr(&ssc->vio_lk, LK_RELEASE);
		break;
	}
	case PCMTRIG_STOP:
	case PCMTRIG_ABORT:
		ch->run = 0;
		lockmgr(&ssc->vio_lk, LK_EXCLUSIVE);
		(void)virtio_snd_pcm_start_inst(0, ssc->stream_id, 0);
		lockmgr(&ssc->vio_lk, LK_RELEASE);
		break;
	default:
		break;
	}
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
	return (&ch->ssc->caps);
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
evsnd_mixer_init(struct snd_mixer *m)
{
	mix_setdevs(m, SOUND_MASK_VOLUME | SOUND_MASK_PCM);
	return (0);
}

static int
evsnd_mixer_set(struct snd_mixer *m, unsigned dev, unsigned left, unsigned right)
{
	(void)m; (void)dev; (void)left; (void)right;
	return (0);
}

static u_int32_t
evsnd_mixer_setrecsrc(struct snd_mixer *m, u_int32_t src)
{
	(void)m; (void)src;
	return (0);
}

static kobj_method_t evsnd_mixer_methods[] = {
	KOBJMETHOD(mixer_init, evsnd_mixer_init),
	KOBJMETHOD(mixer_set, evsnd_mixer_set),
	KOBJMETHOD(mixer_setrecsrc, evsnd_mixer_setrecsrc),
	KOBJMETHOD_END
};
MIXER_DECLARE(evsnd_mixer);

static int
evsnd_probe(device_t dev)
{
	device_set_desc(dev, "Easy Hypervisor virtio-snd PCM");
	return (0);
}

static int
evsnd_attach(device_t dev)
{
	struct evcore_snd_softc *ssc = device_get_ivars(dev);
	struct evcore_softc *esc;
	char status[SND_STATUSLEN];
	int rc;

	if (ssc == NULL)
		return (ENXIO);
	esc = ssc->parent;
	if (esc == NULL)
		return (ENXIO);
	lockinit(&ssc->vio_lk, "evsnd", 0, 0);
	ssc->tmp = kmalloc(32768, M_DEVBUF, M_WAITOK | M_ZERO);
	ssc->cap_fmts[0] = SND_FORMAT(AFMT_S16_LE, 2, 0);
	ssc->cap_fmts[1] = 0;
	ssc->caps.minspeed = 8000;
	ssc->caps.maxspeed = 48000;
	ssc->caps.fmtlist = ssc->cap_fmts;
	ssc->caps.caps = 0;
	pcm_setflags(dev, pcm_getflags(dev) | SD_F_MPSAFE);
	rc = pcm_register(dev, ssc, 1, 0);
	if (rc != 0) {
		device_printf(dev, "pcm_register failed rc=%d\n", rc);
		return (ENXIO);
	}
	rc = pcm_addchan(dev, PCMDIR_PLAY, &evsnd_chan_class, ssc);
	if (rc != 0) {
		device_printf(dev, "pcm_addchan failed rc=%d\n", rc);
		return (ENXIO);
	}
	ksnprintf(status, SND_STATUSLEN, "on %s",
	    device_get_nameunit(device_get_parent(dev)));
	(void)pcm_setstatus(dev, status);
	(void)mixer_init(dev, &evsnd_mixer_class, ssc);
	ssc->stop = 0;
	ssc->done = 0;
	device_printf(dev, "virtio-snd registered as sound(4) PCM\n");
	return (0);
}

static int
evsnd_detach(device_t dev)
{
	struct evcore_snd_softc *ssc = pcm_getdevinfo(dev);
	int i;

	if (ssc == NULL)
		return (0);
	if (ssc->td != NULL) {
		ssc->stop = 1;
		wakeup(ssc);
		for (i = 0; i < 200 && !ssc->done && ssc->td != NULL; i++)
			tsleep(ssc, 0, "evsndw", 1);
	}
	lockmgr(&ssc->vio_lk, LK_EXCLUSIVE);
	(void)virtio_snd_pcm_start_inst(0, ssc->stream_id, 0);
	lockmgr(&ssc->vio_lk, LK_RELEASE);
	(void)pcm_unregister(dev);
	if (ssc->tmp != NULL) {
		kfree(ssc->tmp, M_DEVBUF);
		ssc->tmp = NULL;
	}
	lockuninit(&ssc->vio_lk);
	return (0);
}

static device_method_t evsnd_methods[] = {
	DEVMETHOD(device_probe, evsnd_probe),
	DEVMETHOD(device_attach, evsnd_attach),
	DEVMETHOD(device_detach, evsnd_detach),
	DEVMETHOD_END
};

static driver_t evsnd_driver = {
	"pcm",
	evsnd_methods,
	PCM_SOFTC_SIZE
};

/*
 * Register the sound(4) PCM child driver before evcore's DRIVER_MODULE
 * handler runs: adding evcore to the pci devclass synchronously probes the
 * PCI device and calls evcore_attach(), which needs this driver already
 * present in the evcore devclass to probe/attach its "pcm" child.
 */
DRIVER_MODULE_ORDERED(evsnd, evcore, evsnd_driver, &pcm_devclass, NULL, NULL,
    SI_ORDER_FIRST);
MODULE_DEPEND(evcore, sound, SOUND_MINVER, SOUND_PREFVER, SOUND_MAXVER);

static int
evcore_attach(device_t dev)
{
	struct evcore_softc *sc = device_get_softc(dev);
	struct BarMap bars;
	int i, rc;

	device_printf(dev, "vendor=%x device=%x\n", pci_get_vendor(dev),
	    pci_get_device(dev));
	memset(sc, 0, sizeof(*sc));
	sc->dev = dev;
	sc->blk_inst = -1;
	sc->net_inst = -1;
	pci_enable_busmaster(dev);

	if (evcore_map_bars(sc) != 0)
		goto fail;
	if (evcore_alloc_dma(sc) != 0)
		goto fail;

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
		if (evio_blk_attach(sc, &bars) != 0)
			goto fail;
		sc->attached = 1;
		sc->blk_mode = 1;
		return (0);
	}
	if (pci_get_device(dev) == 0x1044) {
		struct EvRngTest t;

		ev_rng_selftest(&sc->hal, &bars, &t);
		if (t.init_rc != 0) {
			device_printf(dev, "virtio_rng_init_pci failed rc=%d\n", t.init_rc);
			goto fail;
		}
		device_printf(dev, "rng feats=0x%llx n1=%d n2=%d data=%02x%02x%02x%02x\n",
		    (unsigned long long)t.feats, t.n1, t.n2,
		    t.data[0], t.data[1], t.data[2], t.data[3]);
		device_printf(dev, t.pass ? "RNG_TEST PASS\n" : "RNG_TEST FAIL\n");
		if (virtio_rng_init_pci_inst(0, &sc->hal, &bars) == 0) {
			uint8_t rnd[64];
			int n = virtio_rng_read_inst(0, rnd, sizeof(rnd));
			if (n > 0) {
				add_buffer_randomness_src((const char *)rnd, n, 0);
				sc->rng_mode = 1;
				device_printf(dev, "virtio-rng added %d bytes to random(4)\n", n);
			} else {
				virtio_rng_shutdown_inst(0);
			}
		}
		sc->attached = 1;
		return (0);
	}
	if (pci_get_device(dev) == 0x1045) {
		struct EvBalloonTest t;

		ev_balloon_selftest(&sc->hal, &bars, &t);
		if (t.init_rc != 0) {
			device_printf(dev, "virtio_balloon_init_pci failed rc=%d\n", t.init_rc);
			goto fail;
		}
		device_printf(dev, "balloon feats=0x%llx num=%u inf=%d actual_inf=%u def=%d actual_def=%u\n",
		    (unsigned long long)t.feats, t.num_pages, t.inf_rc, t.actual_after_inf,
		    t.def_rc, t.actual_after_def);
		device_printf(dev, t.pass ? "BALLOON_TEST PASS\n" : "BALLOON_TEST FAIL\n");
		if (virtio_balloon_init_pci(&sc->hal, &bars) == 0) {
			int krc;

			sc->balloon_stop = 0;
			sc->balloon_done = 0;
			sc->balloon_npages = 0;
			krc = kthread_create(evbal_balloon_thread, sc, &sc->balloon_td,
			    "evballoon");
			if (krc == 0) {
				sc->balloon_mode = 1;
				device_printf(dev, "virtio-balloon registered as native balloon device\n");
			} else {
				device_printf(dev, "kthread_create(evballoon) failed %d\n", krc);
				virtio_balloon_shutdown();
			}
		} else {
			device_printf(dev, "virtio_balloon_init_pci (native) failed\n");
		}
		sc->attached = 1;
		return (0);
	}
	if (pci_get_device(dev) == 0x1041 || pci_get_device(dev) == 0x1000) {
		if (evio_net_attach(sc, &bars) != 0)
			goto fail;
		sc->attached = 1;
		sc->net_mode = 1;
		return (0);
	}

	if (pci_get_device(dev) == 0x1052) {
		struct EvInputTest t;

		ev_input_selftest(&sc->hal, &bars, &t);
		if (t.init_rc != 0) {
			device_printf(dev, "virtio_input_init_pci failed rc=%d\n", t.init_rc);
			goto fail;
		}
		device_printf(dev, "input name=\"%s\" has_key=%d feats=0x%llx\n",
		    t.name, t.has_key, (unsigned long long)t.feats);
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
					sc->input_done = 0;
					if (kthread_create(evinput_thread, sc, &sc->input_td, "evinput") != 0)
						sc->input_td = NULL;
					device_printf(dev, "virtio-input registered as evdev\n");
				} else {
					evdev_free(sc->evdev);
					sc->evdev = NULL;
					virtio_input_shutdown_inst(sc->input_inst);
					virtio_input_free_inst(sc->input_inst);
					sc->input_inst = -1;
				}
			} else {
				virtio_input_shutdown();
			}
		}
		sc->attached = 1;
		return (0);
	}
	if (pci_get_device(dev) == 0x106a) {
		struct EvEvioTest t;

		/*
		 * EVRP over evio-channel: used when no virtio-serial (0x1043) function is
		 * present (the probe falls through to 0x106a in that case).
		 */
		if (evcore_no_serial) {
			rc = evio_channel_init_pci(&sc->hal, &bars);
			if (rc != 0) {
				device_printf(dev, "evio_channel_init_pci failed rc=%d\n", rc);
				goto fail;
			}
			rc = evio_channel_connect(1);
			for (i = 0; rc == 0 && i < 2000; i++) {
				(void)evio_channel_poll();
				if (evio_channel_state() == 2)
					break;
				DELAY(1000);
			}
			if (rc != 0 || evio_channel_state() != 2) {
				device_printf(dev, "evio-channel connect failed rc=%d state=%d\n",
				    rc, evio_channel_state());
				goto fail;
			}
			rc = virtio_rpc_init(&evcore_ops, (const uint8_t *)"dragonfly",
			    (const uint8_t *)"fileos-dragonfly-1");
			if (rc != 0) {
				device_printf(dev, "virtio_rpc_init failed rc=%d\n", rc);
				goto fail;
			}
			sc->rpc_evio = 1;
			sc->stopped = 0;
			sc->attached = 1;
			if (evcore_start_thread(sc) != 0) {
				device_printf(dev, "evcore_start_thread failed\n");
				sc->attached = 0;
				goto fail;
			}
			device_printf(dev, "EVRP RPC server running on evio-channel\n");
			return (0);
		}
		ev_evio_selftest(&sc->hal, &bars, &t);
		if (t.ch_init_rc != 0) {
			device_printf(dev, "evio_channel_init_pci failed rc=%d\n", t.ch_init_rc);
			goto fail;
		}
		device_printf(dev, "evio-channel state=%d send=%d recv=%d data=%.32s\n",
		    t.state, t.send_rc, t.recv_rc, t.data);
		device_printf(dev, t.ch_pass ? "EVIO_CHANNEL_TEST PASS\n" : "EVIO_CHANNEL_TEST FAIL\n");
		sc->attached = 1;
		sc->evio_mode = 1;
		return 0;
	}
	if (pci_get_device(dev) == 0x1050) {
		struct EvioGpuTest t;

		ev_gpu_selftest(&sc->hal, &bars, &t);
		if (t.init_rc != 0) {
			device_printf(dev, "virtio_gpu_init_pci failed rc=%d\n", t.init_rc);
			goto fail;
		}
		device_printf(dev, "gpu disp=%ux%u fb=%ux%u flush=%d\n",
		    t.disp_w, t.disp_h, t.width, t.height, t.flush_rc);
		device_printf(dev, t.pass ? "GPU_TEST PASS\n" : "GPU_TEST FAIL\n");
		sc->attached = 1;
		sc->gpu_mode = 1;
		return (0);
	}
	if (pci_get_device(dev) == 0x1059) {
		struct EvSndTest t;
		struct evcore_snd_softc *ssc;

		ev_snd_selftest(&sc->hal, &bars, &t);
		if (t.init_rc != 0) {
			device_printf(dev, "virtio_snd_init_pci failed rc=%d\n", t.init_rc);
			goto fail;
		}
		device_printf(dev, "snd streams=%u dir=%u setup=%d play=%d\n",
		    t.streams, t.direction, t.setup_rc, t.play_rc);
		device_printf(dev, t.pass ? "SND_TEST PASS\n" : "SND_TEST FAIL\n");
		if (virtio_snd_init_pci_inst(0, &sc->hal, &bars) != 0) {
			device_printf(dev, "virtio_snd_init_pci (native) failed\n");
			goto fail;
		}
			ssc = kmalloc(sizeof(*ssc), M_DEVBUF, M_WAITOK | M_ZERO);
		ssc->parent = sc;
		ssc->stream_id = 0;
		sc->snd_child = device_add_child(dev, "pcm", -1);
		if (sc->snd_child != NULL)
			device_set_ivars(sc->snd_child, ssc);
		if (sc->snd_child == NULL) {
			device_printf(dev, "device_add_child(pcm) failed\n");
			kfree(ssc, M_DEVBUF);
			goto fail;
		}
		if (device_probe_and_attach(sc->snd_child) != 0) {
			device_printf(dev, "device_probe_and_attach(pcm) failed\n");
			device_delete_child(dev, sc->snd_child);
			sc->snd_child = NULL;
			kfree(ssc, M_DEVBUF);
			goto fail;
		}
		sc->attached = 1;
		sc->snd_mode = 1;
		return (0);
	}
	if (pci_get_device(dev) == 0x106b) {
		struct EvEvioTest t;

		if (evcore_no_serial) {
			/* evio-channel owns the shared dma_pool in RPC mode */
			sc->attached = 1;
			sc->evio_mode = 1;
			return (0);
		}
		ev_evio_selftest(&sc->hal, &bars, &t);
		if (t.shm_init_rc != 0) {
			device_printf(dev, "evio_shmem_init_pci failed rc=%d\n", t.shm_init_rc);
			goto fail;
		}
		device_printf(dev, "evio-shmem base=%llx size=%llu notify=%d\n",
		    (unsigned long long)t.shm_base, (unsigned long long)t.shm_size, t.shm_notify_rc);
		device_printf(dev, t.shm_pass ? "EVIO_SHMEM_TEST PASS\n" : "EVIO_SHMEM_TEST FAIL\n");
		sc->attached = 1;
		sc->evio_mode = 1;
		return 0;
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
	if (evcore_start_thread(sc) != 0) {
		device_printf(dev, "evcore_start_thread failed\n");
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
	struct evcore_softc *sc = device_get_softc(dev);

	(void)dev;
	if (!sc->attached)
		return (0);
	sc->stopped = 1;
	wakeup(sc);
	sc->attached = 0;
	sc->port = 0;
	if (sc->blk_mode)
		evio_blk_detach(sc);
	if (sc->net_mode)
		evio_net_detach(sc);
	if (sc->snd_child != NULL) {
		(void)device_detach(sc->snd_child);
		device_delete_child(dev, sc->snd_child);
		sc->snd_child = NULL;
		virtio_snd_shutdown_inst(0);
	}
	if (sc->input_mode) {
		int i;

		sc->input_stop = 1;
		wakeup(sc);
		for (i = 0; i < 200 && !sc->input_done && sc->input_td != NULL; i++)
			tsleep(sc, 0, "evinputw", 1);
		if (sc->evdev != NULL) {
			evdev_unregister(sc->evdev);
			evdev_free(sc->evdev);
			sc->evdev = NULL;
		}
		virtio_input_shutdown();
		sc->input_mode = 0;
	}
	if (sc->balloon_mode) {
		int i;

		sc->balloon_stop = 1;
		wakeup(sc);
		for (i = 0; i < 200 && !sc->balloon_done && sc->balloon_td != NULL; i++)
			tsleep(sc, 0, "evbalw", 1);
		for (i = sc->balloon_npages - 1; i >= 0; i--) {
			vm_page_t m = sc->balloon_pages[i];
			uint32_t pfn = (uint32_t)(VM_PAGE_TO_PHYS(m) >> PAGE_SHIFT);

			(void)virtio_balloon_deflate(&pfn, 1);
			vm_page_freezwq(m);
		}
		sc->balloon_npages = 0;
		virtio_balloon_shutdown();
		sc->balloon_mode = 0;
	}
	if (sc->rng_mode)
		virtio_rng_shutdown_inst(0);
	if (!sc->blk_mode && !sc->rng_mode && !sc->balloon_mode && !sc->net_mode &&
	    !sc->input_mode && !sc->gpu_mode &&
	    !sc->snd_mode && !sc->evio_mode)
		virtio_serial_shutdown();
	sc->blk_mode = 0;
	sc->rng_mode = 0;
	sc->balloon_mode = 0;
	sc->net_mode = 0;
	sc->input_mode = 0;
	sc->gpu_mode = 0;
	sc->snd_mode = 0;
	sc->evio_mode = 0;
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
	device_t dev;
	(void)mod;
	(void)data;
	switch (type) {
	case MOD_LOAD:
		/* vgapci claims modern virtio-gpu first (class 0x030000); detach it so our
		 * BUS_PROBE_SPECIFIC probe gets a chance. */
		dev = pci_find_device(0x1af4, 0x1050);
		if (dev != NULL) {
			device_t *kids = NULL;
			int nkids = 0;
			device_get_children(dev, &kids, &nkids);
			for (int ki = 0; ki < nkids; ki++)
				(void)device_detach(kids[ki]);
			if (kids != NULL)
				kfree(kids, M_TEMP);
			/*
			 * vgapci(4) has no device_detach method, so device_detach() returns
			 * ENXIO.  Drive the GPU directly through evcore_attach(); it only uses
			 * the generic PCI/bus methods which vgapci forwards to the parent.
			 */
			evcore_attach(dev);
		}
		return (0);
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
