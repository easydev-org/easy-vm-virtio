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
#include <sys/reboot.h>
#include <sys/exec.h>
#include <sys/file.h>
#include <sys/filedesc.h>
#include <sys/wait.h>
#include <sys/signalvar.h>
#include <sys/vfs_syscalls.h>
#include <sys/buf.h>
#include <sys/bufq.h>
#include <sys/disk.h>
#include <sys/disklabel.h>
#include <sys/dkio.h>
#include <sys/conf.h>
#include <sys/mbuf.h>
#include <sys/ioctl.h>
#include <net/if.h>
#include <net/if_ether.h>
#include <net/if_stats.h>
#include <dev/dkvar.h>
#include <dev/pci/pciio.h>
#include <dev/pci/pcireg.h>
#include <dev/pci/pcivar.h>
#include <dev/pci/pcidevs.h>
#include <sys/rndsource.h>
#include <uvm/uvm_extern.h>
#include <uvm/uvm_page.h>
#include <dev/wscons/wsconsio.h>
#include <dev/wscons/wsksymdef.h>
#include <dev/wscons/wsksymvar.h>
#include <dev/wscons/wskbdvar.h>
#include <dev/audio/audio_if.h>

#include <arch/x86/include/cpu.h>

#include <prop/proplib.h>
#include <uvm/uvm_extern.h>
#include <uvm/uvm_map.h>
#include <machine/vmparam.h>
#include <machine/pmap.h>

extern int x86_mem_add_mapping(bus_addr_t, bus_size_t, int, bus_space_handle_t *);

#include "evcore_abi.h"

/* ABI structs and externs come from evcore_abi.h. */

/* ---- per-instance state ---- */

#define EVCORE_BARS 6
#define EVCORE_DMA_SIZE (4 * 1024 * 1024)

struct evcore_bar {
	bus_space_tag_t tag;
	bus_space_handle_t handle;
	bus_size_t size;
	void *va;
};

struct evcore_snd_state;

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
	size_t dma_off;

	int attached;
	int port;
	int blk_mode;
	int input_mode;
	device_t wskbd;
	lwp_t *input_lwp;
	volatile int input_stop;
	volatile int input_done;
	int gpu_mode;
	int snd_mode;
	struct evcore_snd_state *snd_ss;
	device_t snd_pdev;
	int evio_mode;
	int rpc_evio;
	int rng_mode;
	int balloon_mode;
#define EVBALLOON_MAX_PAGES 8192
	struct vm_page *balloon_pages[EVBALLOON_MAX_PAGES];
	int balloon_npages;
	lwp_t *balloon_lwp;
	volatile int balloon_stop;
	volatile int balloon_done;
	int net_mode;
	struct krndsource rnd_source;
	lwp_t *lwp;
	kmutex_t lock;
	kcondvar_t cv;
	int stopped;

	struct HalTable hal;

	/* Real block device (dk(4) over the virtio-blk core instance) */
	struct dk_softc blk_dk;
	struct disk *blk_disk;
	int blk_inst;
	int blk_attached;
	kmutex_t blk_mutex;
	/* Real network interface (ifnet over the virtio-net core instance) */
	struct ethercom net_ec;
	int net_inst;
	int net_attached;
	lwp_t *net_lwp;
	kmutex_t net_mutex;
	volatile int net_stop;
	volatile int net_done;
};

static int evcore_rpc_evio_mode;

/* Forward declarations of the block and network drivers. */
static int evio_blk_attach(struct evcore_softc *sc, struct BarMap *bars);
static void evio_blk_detach(struct evcore_softc *sc);
static int evio_net_attach(struct evcore_softc *sc, struct BarMap *bars);
static void evio_net_detach(struct evcore_softc *sc);
static int evio_blk_devsw_init(void);
static void evio_blk_devsw_fini(void);
static int evio_net_if_init(void);
static void evio_net_if_fini(void);

static kmutex_t evcore_dma_lock;

static inline uint64_t
ev_rdtsc_ns(void)
{
	struct bintime bt;

	getbinuptime(&bt);
	return ((uint64_t)bt.sec * 1000000000ULL + ((uint64_t)bt.frac >> 32));
}

/* ---- HAL implementation ---- */

/* MMIO accessors come from evcore_abi.h. */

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



/* ---- delete_file (VFS remove/rmdir, recursive optional) ---- */

static int
ev_unlink_path(const char *p)
{
	struct pathbuf *pb;
	struct nameidata nd;
	struct vnode *vp;
	int error;

	pb = pathbuf_create(p);
	if (pb == NULL)
		return (ENOMEM);
	NDINIT(&nd, DELETE, LOCKPARENT | LOCKLEAF | TRYEMULROOT, pb);
	error = namei(&nd);
	if (error != 0) {
		pathbuf_destroy(pb);
		return (error);
	}
	vp = nd.ni_vp;
	if ((vp->v_vflag & VV_ROOT) != 0) {
		error = EBUSY;
		goto abort;
	}
	if (vp->v_type == VDIR) {
		error = VOP_RMDIR(nd.ni_dvp, nd.ni_vp, &nd.ni_cnd);
		vput(nd.ni_dvp);
		pathbuf_destroy(pb);
		return (error);
	}
	error = VOP_REMOVE(nd.ni_dvp, nd.ni_vp, &nd.ni_cnd);
	vput(nd.ni_dvp);
	pathbuf_destroy(pb);
	return (error);
abort:
	VOP_ABORTOP(nd.ni_dvp, &nd.ni_cnd);
	if (nd.ni_dvp == vp)
		vrele(nd.ni_dvp);
	else
		vput(nd.ni_dvp);
	vput(vp);
	pathbuf_destroy(pb);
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

	if (!recursive)
		return (ev_unlink_path(p) == 0 ? 0 : -1);
	list = kmem_alloc(4096, KM_SLEEP);
	if (list == NULL)
		return (-ENOMEM);
	/* Try to list; if not a directory, just unlink. */
	error = ops_list_dir(NULL, (const uint8_t *)p, strlen(p), (uint8_t *)list, 4096);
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
			if (pos + nl > (uint32_t)error || plen + 1 + nl + 1 > sizeof(sub))
				break;
			memcpy(sub, p, plen);
			sub[plen] = '/';
			memcpy(sub + plen + 1, list + pos, nl);
			sub[plen + 1 + nl] = 0;
			pos += nl;
			(void)ev_delete_rec(sub, 1);
		}
	}
	kmem_free(list, 4096);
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
struct evproc {
	int used;
	int pid;
	int out_fd;
	int err_fd;
	int reaped;
	int out_eof;
	int err_eof;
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
	int out_wr;
	int err_wr;
	int out_rd;
	int err_rd;
};

static void
evproc_free_args(struct evspawn_args *sa)
{
	int i;

	if (sa == NULL)
		return;
	if (sa->shell != NULL)
		kmem_free(sa->shell, strlen(sa->shell) + 1);
	if (sa->cwd != NULL)
		kmem_free(sa->cwd, strlen(sa->cwd) + 1);
	for (i = 0; i < 17; i++) {
		if (sa->argv[i] != NULL)
			kmem_free(sa->argv[i], strlen(sa->argv[i]) + 1);
		if (sa->env[i] != NULL)
			kmem_free(sa->env[i], strlen(sa->env[i]) + 1);
	}
	kmem_free(sa, sizeof(*sa));
}

static int
ev_fd_close(int fd)
{
	if (fd < 0 || fd_getfile(fd) == NULL)
		return (EBADF);
	return (fd_close(fd));
}

static int
ev_fetch_element(char *const *array, size_t index, char **value)
{
	return (copyin(array + index, value, sizeof(*value)));
}

static void
evproc_child(void *arg)
{
	struct evspawn_args *sa = arg;
	struct lwp *l = curlwp;
	struct proc *p = l->l_proc;
	char *eargv[20];
	char *eargv_p[20];
	char *eenv[17];
	int eargc, envc, i, fd, error;
	register_t rv;
	size_t total, need;
	vaddr_t base, cur, addr;
	char *upath;
	char **uargv, **uenvp;

	/* Do not inherit kernel-thread SIGCHLD policy (we want waitable children). */
	p->p_flag &= ~(PK_NOCLDWAIT | PK_CLDSIGIGN);

	/* Close the read ends in the child. */
	if (sa->out_rd >= 0) {
		ev_fd_close(sa->out_rd);
	}
	if (sa->err_rd >= 0) {
		ev_fd_close(sa->err_rd);
	}

	/* stdin <- /dev/null, stdout/stderr <- pipes */
	if (fd_open("/dev/null", O_RDONLY, 0, &fd) == 0) {
		if (fd != 0)
			(void)dodup(l, fd, 0, 0, &rv);
		if (fd > 2)
			(void)ev_fd_close(fd);
	}
	(void)dodup(l, sa->out_wr, 1, 0, &rv);
	(void)dodup(l, sa->err_wr, 2, 0, &rv);
	if (sa->out_wr > 2)
		(void)ev_fd_close(sa->out_wr);
	if (sa->err_wr > 2)
		(void)ev_fd_close(sa->err_wr);

	if (sa->cwd != NULL)
		(void)do_sys_chdir(l, sa->cwd, UIO_SYSSPACE, &rv);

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

	if (eargc == 0 || eargv[0] == NULL) {
		mutex_enter(p->p_lock);
		exit1(l, 127, 0);
	}

	/* Compute user-stack blob size: strings + pointer arrays. */
	total = 0;
	for (i = 0; i < eargc; i++)
		total += strlen(eargv[i]) + 1;
	for (i = 0; i < envc; i++)
		total += strlen(eenv[i]) + 1;
	total += (size_t)(eargc + 1 + envc + 1) * sizeof(char *);
	total = round_page(total + 16);
	addr = (vaddr_t)STACK_ALLOC(USRSTACK, total);
	if (uvm_map(&p->p_vmspace->vm_map, &addr, total, NULL,
	    UVM_UNKNOWN_OFFSET, 0,
	    UVM_MAPFLAG(UVM_PROT_RW, UVM_PROT_RW, UVM_INH_COPY,
	    UVM_ADV_NORMAL,
	    UVM_FLAG_FIXED | UVM_FLAG_OVERLAY | UVM_FLAG_COPYONW)) != 0) {
		mutex_enter(p->p_lock);
		exit1(l, 127, 0);
	}
	p->p_vmspace->vm_maxsaddr = (void *)STACK_MAX(addr, total);
	base = (vaddr_t)addr;
	cur = base;
	for (i = 0; i < eargc; i++) {
		size_t len = strlen(eargv[i]) + 1;
		if (copyout(eargv[i], (void *)cur, len) != 0)
			goto fail;
		eargv_p[i] = (char *)cur;
		cur += len;
	}
	upath = (char *)base;
	for (i = 0; i < envc; i++) {
		size_t len = strlen(eenv[i]) + 1;
		if (copyout(eenv[i], (void *)cur, len) != 0)
			goto fail;
		eenv[i] = (char *)cur;
		cur += len;
	}
	cur = roundup(cur, sizeof(char *));
	uargv = (char **)cur;
	need = (size_t)(eargc + 1) * sizeof(char *);
	if (cur + need > base + total)
		goto fail;
	if (copyout(eargv_p, (void *)cur, (eargc) * sizeof(char *)) != 0)
		goto fail;
	cur += need;
	uenvp = (char **)cur;
	need = (size_t)(envc + 1) * sizeof(char *);
	if (cur + need > base + total)
		goto fail;
	if (copyout(eenv, (void *)cur, (envc) * sizeof(char *)) != 0)
		goto fail;

	error = execve1(l, true, upath, -1, uargv, uenvp, ev_fetch_element);
	if (error == EJUSTRETURN) {
		evproc_free_args(sa);
		cpu_spawn_return(l);
		return;
	}
fail:
	mutex_enter(p->p_lock);
	exit1(l, 127, 0);
}

static int32_t
ops_proc_spawn(void *ctx, const uint8_t *shell, size_t shell_len,
    const struct EvrpStr *argv, size_t argc, const uint8_t *cwd, size_t cwd_len,
    const struct EvrpStr *env, size_t envc, uint32_t timeout_sec, uint64_t *out_pid)
{
	struct lwp *l = curlwp;
	struct evspawn_args *sa;
	struct proc *p0 = l->l_proc;
	register_t rv[2];
	int pfd[2], efd[2], error, i, slot = -1;

	(void)ctx;
	(void)timeout_sec;
	for (i = 0; i < EVPROC_MAX; i++)
		if (!evprocs[i].used) { slot = i; break; }
	if (slot < 0)
		return (-ENOMEM);
	if (argc > 16 || envc > 16)
		return (-E2BIG);
	sa = kmem_zalloc(sizeof(*sa), KM_SLEEP);
	if (sa == NULL)
		return (-ENOMEM);
	sa->out_rd = sa->err_rd = -1;
	if (shell_len > 0) {
		sa->shell = kmem_alloc(shell_len + 1, KM_SLEEP);
		memcpy(sa->shell, shell, shell_len);
		sa->shell[shell_len] = 0;
	}
	if (cwd_len > 0) {
		sa->cwd = kmem_alloc(cwd_len + 1, KM_SLEEP);
		memcpy(sa->cwd, cwd, cwd_len);
		sa->cwd[cwd_len] = 0;
	}
	for (i = 0; i < (int)argc; i++) {
		sa->argv[i] = kmem_alloc(argv[i].len + 1, KM_SLEEP);
		memcpy(sa->argv[i], argv[i].p, argv[i].len);
		sa->argv[i][argv[i].len] = 0;
	}
	sa->argv[argc] = NULL;
	sa->argc = (int)argc;
	for (i = 0; i < (int)envc; i++) {
		sa->env[i] = kmem_alloc(env[i].len + 1, KM_SLEEP);
		memcpy(sa->env[i], env[i].p, env[i].len);
		sa->env[i][env[i].len] = 0;
	}
	sa->env[envc] = NULL;
	sa->envc = (int)envc;

	error = pipe1(l, pfd, O_NONBLOCK);
	if (error != 0)
		goto fail;
	error = pipe1(l, efd, O_NONBLOCK);
	if (error != 0) {
		(void)ev_fd_close(pfd[0]);
		(void)ev_fd_close(pfd[1]);
		goto fail;
	}
	sa->out_rd = pfd[0];
	sa->out_wr = pfd[1];
	sa->err_rd = efd[0];
	sa->err_wr = efd[1];

	/*
	 * proc0 (the kernel-thread process) has PK_NOCLDWAIT; children would be
	 * reparented to init instead of becoming waitable zombies.  Clear it so
	 * we can reap our jobs.
	 */
	mutex_enter(&proc_lock);
	p0->p_flag &= ~(PK_NOCLDWAIT | PK_CLDSIGIGN);
	mutex_exit(&proc_lock);

	error = fork1(l, 0, SIGCHLD, NULL, 0, evproc_child, sa, rv);
	if (error != 0) {
		(void)ev_fd_close(pfd[0]); (void)ev_fd_close(pfd[1]);
		(void)ev_fd_close(efd[0]); (void)ev_fd_close(efd[1]);
		goto fail;
	}
	/* Parent: close write ends so EOF is visible when the child exits. */
	(void)ev_fd_close(pfd[1]);
	(void)ev_fd_close(efd[1]);

	evprocs[slot].used = 1;
	evprocs[slot].pid = (int)rv[0];
	evprocs[slot].out_fd = pfd[0];
	evprocs[slot].err_fd = efd[0];
	evprocs[slot].reaped = 0;
	evprocs[slot].out_eof = 0;
	evprocs[slot].err_eof = 0;
	evprocs[slot].code = 0;
	evprocs[slot].sig = 0;
	*out_pid = (uint64_t)rv[0];
	return (0);
fail:
	evproc_free_args(sa);
	return (-error);
}

static size_t
evproc_drain(int fd, uint8_t *buf, size_t cap, int *eof)
{
	file_t *fp;
	register_t rv;
	int error;

	if (fd < 0 || cap == 0)
		return (0);
	fp = fd_getfile(fd);
	if (fp == NULL) {
		*eof = 1;
		return (0);
	}
	rv = 0;
	error = dofileread(fd, fp, buf, cap, &fp->f_offset,
	    FOF_UPDATE_OFFSET, &rv);
	if (error == 0 && rv == 0)
		*eof = 1;
	return ((size_t)rv);
}

static int32_t
ops_proc_poll(void *ctx, uint64_t pid, uint8_t *out, size_t outcap, size_t *outlen,
    uint8_t *err, size_t errcap, size_t *errlen, uint8_t *exited,
    int32_t *code, int32_t *sig)
{
	struct evproc *pr;
	int wpid, status, error;

	(void)ctx;
	pr = evproc_find((int)pid);
	if (pr == NULL)
		return (-ESRCH);
	*outlen = 0;
	*errlen = 0;
	*outlen = evproc_drain(pr->out_fd, out, outcap, &pr->out_eof);
	*errlen = evproc_drain(pr->err_fd, err, errcap, &pr->err_eof);

	if (!pr->reaped) {
		wpid = (int)pid;
		status = 0;
		error = do_sys_wait(&wpid, &status, WNOHANG, NULL);
		if (error == 0 && wpid != 0) {
			pr->reaped = 1;
			if (WIFEXITED(status)) {
				pr->code = WEXITSTATUS(status);
				pr->sig = 0;
			} else if (WIFSIGNALED(status)) {
				pr->code = -1;
				pr->sig = WTERMSIG(status);
			}
			/* Child is gone; drain any output that arrived before exit. */
			if (!pr->out_eof && *outlen < outcap)
				*outlen += evproc_drain(pr->out_fd, out + *outlen,
				    outcap - *outlen, &pr->out_eof);
			if (!pr->err_eof && *errlen < errcap)
				*errlen += evproc_drain(pr->err_fd, err + *errlen,
				    errcap - *errlen, &pr->err_eof);
		}
	}
	if (pr->reaped && pr->out_eof && pr->err_eof) {
		if (pr->out_fd >= 0) { (void)ev_fd_close(pr->out_fd); pr->out_fd = -1; }
		if (pr->err_fd >= 0) { (void)ev_fd_close(pr->err_fd); pr->err_fd = -1; }
		*exited = 1;
		*code = pr->code;
		*sig = pr->sig;
		pr->used = 0;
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
	ksiginfo_t ksi;
	register_t rv;
	int error;

	(void)ctx;
	KSI_INIT(&ksi);
	ksi.ksi_signo = SIGKILL;
	ksi.ksi_code = SI_USER;
	ksi.ksi_pid = curlwp->l_proc->p_pid;
	ksi.ksi_uid = kauth_cred_geteuid(curlwp->l_cred);
	error = kill1(curlwp, (pid_t)pid, &ksi, &rv);
	return (error != 0 ? -error : 0);
}

static volatile int evcore_shutdown_mode = -1;

static int32_t
ops_shutdown(void *ctx, uint8_t mode)
{
	(void)ctx;
	/* Deferred to the poll thread so the RPC reply is transmitted first. */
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


/* ---- evio_blk pseudo device (gives the dk_softc a device_t) ---- */

struct evio_blk_dev_softc {
	struct evcore_softc *ev;
};

CFDRIVER_DECL(evblk, DV_DISK, NULL);

static devmajor_t evio_blk_bmajor = -1, evio_blk_cmajor = -1;
static devmajor_t evio_net_bmajor = -1, evio_net_cmajor = -1;

static int evio_blk_open(dev_t, int, int, struct lwp *);
static int evio_blk_close(dev_t, int, int, struct lwp *);
static void evio_blk_strategy(struct buf *);
static int evio_blk_ioctl(dev_t, u_long, void *, int, struct lwp *);
static int evio_blk_size(dev_t);

static int
evio_blk_match(device_t parent, cfdata_t cf, void *aux)
{
	(void)parent; (void)cf; (void)aux;
	return (1);
}

static void
evio_blk_attach_dev(device_t parent, device_t self, void *aux)
{
	struct evio_blk_dev_softc *dsc = device_private(self);

	(void)parent;
	dsc->ev = aux;
}

static int
evio_blk_detach_dev(device_t self, int flags)
{
	(void)self; (void)flags;
	return (0);
}

CFATTACH_DECL3_NEW(evblk, sizeof(struct evio_blk_dev_softc),
    evio_blk_match, evio_blk_attach_dev, evio_blk_detach_dev, NULL, NULL, NULL,
    DVF_DETACH_SHUTDOWN);

static struct cfdata evio_blk_cfdata;
static device_t evio_blk_pdev;

static struct evcore_softc *
evio_blk_lookup(dev_t dev)
{
	device_t d = device_lookup(&evblk_cd, DISKUNIT(dev));
	struct evio_blk_dev_softc *dsc;

	if (d == NULL)
		return (NULL);
	dsc = device_private(d);
	return (dsc != NULL ? dsc->ev : NULL);
}

static dev_type_read(evio_blk_read);
static dev_type_write(evio_blk_write);
static dev_type_dump(evio_blk_dump);
static dev_type_discard(evio_blk_discard_op);

static const struct bdevsw evio_blk_bdevsw = {
	.d_open = evio_blk_open,
	.d_close = evio_blk_close,
	.d_strategy = evio_blk_strategy,
	.d_ioctl = evio_blk_ioctl,
	.d_dump = evio_blk_dump,
	.d_psize = evio_blk_size,
	.d_discard = evio_blk_discard_op,
	.d_flag = D_DISK,
};

static const struct cdevsw evblk_cdevsw = {
	.d_open = evio_blk_open,
	.d_close = evio_blk_close,
	.d_read = evio_blk_read,
	.d_write = evio_blk_write,
	.d_ioctl = evio_blk_ioctl,
	.d_stop = nostop,
	.d_tty = notty,
	.d_poll = nopoll,
	.d_mmap = nommap,
	.d_kqfilter = nokqfilter,
	.d_discard = evio_blk_discard_op,
	.d_flag = D_DISK,
};

static int
evio_blk_devsw_init(void)
{
	int error;

	evio_blk_bmajor = evio_blk_cmajor = -1;
	error = devsw_attach("evblk", &evio_blk_bdevsw, &evio_blk_bmajor,
	    &evblk_cdevsw, &evio_blk_cmajor);
	if (error != 0)
		return (error);
	error = config_cfdriver_attach(&evblk_cd);
	if (error != 0) {
		devsw_detach(&evio_blk_bdevsw, &evblk_cdevsw);
		return (error);
	}
	error = config_cfattach_attach(evblk_cd.cd_name, &evblk_ca);
	if (error != 0) {
		config_cfdriver_detach(&evblk_cd);
		devsw_detach(&evio_blk_bdevsw, &evblk_cdevsw);
		return (error);
	}
	return (0);
}

static void
evio_blk_devsw_fini(void)
{
	(void)config_cfattach_detach(evblk_cd.cd_name, &evblk_ca);
	(void)config_cfdriver_detach(&evblk_cd);
	devsw_detach(&evio_blk_bdevsw, &evblk_cdevsw);
}

struct evio_net_dev_softc {
	struct evcore_softc *ev;
};

CFDRIVER_DECL(evio_net, DV_IFNET, NULL);

static int
evio_net_if_init(void)
{
	evio_net_bmajor = evio_net_cmajor = -1;
	return (config_cfdriver_attach(&evio_net_cd));
}

static void
evio_net_if_fini(void)
{
	(void)config_cfdriver_detach(&evio_net_cd);
}

static void ev_unmap_bars(struct evcore_softc *sc);

/* ---- real virtio-blk block device (dk(4)) ---- */

static int
evio_blk_open(dev_t dev, int flags, int fmt, struct lwp *l)
{
	struct evcore_softc *sc = evio_blk_lookup(dev);
	int ret;

	if (sc == NULL || !sc->blk_attached)
		return (ENXIO);
	ret = dk_open(&sc->blk_dk, dev, flags, fmt, l);
	return (ret);
}

static int
evio_blk_close(dev_t dev, int flags, int fmt, struct lwp *l)
{
	struct evcore_softc *sc = evio_blk_lookup(dev);

	if (sc == NULL)
		return (ENXIO);
	return (dk_close(&sc->blk_dk, dev, flags, fmt, l));
}

static void
evio_blk_strategy(struct buf *bp)
{
	struct evcore_softc *sc = evio_blk_lookup(bp->b_dev);

	if (sc == NULL || !sc->blk_attached) {
		bp->b_error = ENXIO;
		bp->b_resid = bp->b_bcount;
		biodone(bp);
		return;
	}
	dk_strategy(&sc->blk_dk, bp);
}

static int
evio_blk_ioctl(dev_t dev, u_long cmd, void *addr, int flag, struct lwp *l)
{
	struct evcore_softc *sc = evio_blk_lookup(dev);
	int error;

	if (sc == NULL)
		return (ENXIO);
	if (cmd == DIOCCACHESYNC) {
		if ((flag & FWRITE) == 0)
			return (EBADF);
		error = virtio_blk_flush_inst(sc->blk_inst);
		return (error < 0 ? EIO : 0);
	}
	return (dk_ioctl(&sc->blk_dk, dev, cmd, addr, flag, l));
}

static int
evio_blk_size(dev_t dev)
{
	struct evcore_softc *sc = evio_blk_lookup(dev);

	if (sc == NULL)
		return (-1);
	return (dk_size(&sc->blk_dk, dev));
}

static int
evio_blk_read(dev_t dev, struct uio *uio, int ioflag)
{
	(void)ioflag;
	return (physio(evio_blk_strategy, NULL, dev, B_READ, minphys, uio));
}

static int
evio_blk_write(dev_t dev, struct uio *uio, int ioflag)
{
	(void)ioflag;
	return (physio(evio_blk_strategy, NULL, dev, B_WRITE, minphys, uio));
}

static int
evio_blk_dump(dev_t dev, daddr_t blkno, void *va, size_t size)
{
	(void)dev; (void)blkno; (void)va; (void)size;
	return (ENXIO);
}

static int
evio_blk_discard_op(dev_t dev, off_t pos, off_t len)
{
	(void)dev; (void)pos; (void)len;
	return (EOPNOTSUPP);
}

static struct evcore_softc *
evio_blk_dev_ev(device_t self)
{
	struct evio_blk_dev_softc *dsc = device_private(self);

	return (dsc != NULL ? dsc->ev : NULL);
}

static int
evio_blk_diskstart(device_t self, struct buf *bp)
{
	struct evcore_softc *sc = evio_blk_dev_ev(self);
	uint64_t sector = (uint64_t)bp->b_rawblkno; /* DEV_BSIZE blocks == virtio 512B sectors */
	int rc;


	mutex_enter(&sc->blk_mutex);
	if ((bp->b_flags & B_READ) != 0)
		rc = virtio_blk_read_inst(sc->blk_inst, sector,
		    (uint8_t *)bp->b_data, bp->b_bcount);
	else
		rc = virtio_blk_write_inst(sc->blk_inst, sector,
		    (const uint8_t *)bp->b_data, bp->b_bcount);
	mutex_exit(&sc->blk_mutex);
	if (rc != (int)bp->b_bcount) {
		bp->b_error = EIO;
		bp->b_resid = bp->b_bcount;
	} else {
		bp->b_error = 0;
		bp->b_resid = 0;
	}
	dk_done(&sc->blk_dk, bp);
	return (0);
}

static int
evio_blk_dumpblocks(device_t self, void *va, daddr_t blkno, int nblk)
{
	struct evcore_softc *sc = evio_blk_dev_ev(self);
	int rc;

	mutex_enter(&sc->blk_mutex);
	rc = virtio_blk_write_inst(sc->blk_inst, (uint64_t)blkno * 8,
	    (const uint8_t *)va, (size_t)nblk * DEV_BSIZE);
	mutex_exit(&sc->blk_mutex);
	return (rc < 0 ? EIO : 0);
}

static int
evio_blk_discard(device_t self, off_t pos, off_t len)
{
	(void)self;
	(void)pos;
	(void)len;
	return (EOPNOTSUPP);
}

static int
evio_blk_lastclose(device_t self)
{
	struct evcore_softc *sc = evio_blk_dev_ev(self);

	mutex_enter(&sc->blk_mutex);
	(void)virtio_blk_flush_inst(sc->blk_inst);
	mutex_exit(&sc->blk_mutex);
	return (0);
}

static int
evio_blk_dk_open(dev_t dev, int flags, int fmt, struct lwp *l)
{
	(void)dev; (void)flags; (void)fmt; (void)l;
	return (0);
}

static int
evio_blk_dk_close(dev_t dev, int flags, int fmt, struct lwp *l)
{
	(void)dev; (void)flags; (void)fmt; (void)l;
	return (0);
}

static const struct dkdriver evio_blk_dkdriver = {
	.d_open = evio_blk_dk_open,
	.d_close = evio_blk_dk_close,
	.d_strategy = evio_blk_strategy,
	.d_minphys = minphys,
	.d_diskstart = evio_blk_diskstart,
	.d_dumpblocks = evio_blk_dumpblocks,
	.d_lastclose = evio_blk_lastclose,
	.d_discard = evio_blk_discard,
};

static int
evio_blk_attach(struct evcore_softc *sc, struct BarMap *bars)
{
	struct dk_softc *dksc = &sc->blk_dk;
	struct disk *dk;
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
		printf("evcore: virtio-blk invalid capacity/blocksize\n");
		virtio_blk_shutdown_inst(inst);
		sc->blk_inst = -1;
		return (ENXIO);
	}
	if (bs < DEV_BSIZE)
		bs = DEV_BSIZE;
	mutex_init(&sc->blk_mutex, MUTEX_DEFAULT, IPL_BIO);
	memset(&evio_blk_cfdata, 0, sizeof(evio_blk_cfdata));
	evio_blk_cfdata.cf_name = evblk_cd.cd_name;
	evio_blk_cfdata.cf_atname = evblk_cd.cd_name;
	evio_blk_cfdata.cf_unit = 0;
	evio_blk_cfdata.cf_fstate = FSTATE_STAR;
	evio_blk_pdev = config_attach_pseudo_acquire(&evio_blk_cfdata, sc);
	if (evio_blk_pdev == NULL) {
		printf("evcore: cannot attach evio-blk pseudo device\n");
		mutex_destroy(&sc->blk_mutex);
		virtio_blk_shutdown_inst(inst);
		sc->blk_inst = -1;
		return (ENXIO);
	}
	sc->dev = evio_blk_pdev;
	dk_init(dksc, sc->dev, DKTYPE_LD);
	disk_init(&dksc->sc_dkdev, dksc->sc_xname, &evio_blk_dkdriver);
	/* geometry in units of the logical sector size */
	dksc->sc_dkdev.dk_geom.dg_secsize = bs;
	dksc->sc_dkdev.dk_geom.dg_secperunit = cap * 512 / bs;
	dksc->sc_dkdev.dk_geom.dg_nsectors = 63;
	dksc->sc_dkdev.dk_geom.dg_ntracks = 16;
	dksc->sc_dkdev.dk_geom.dg_ncylinders =
	    dksc->sc_dkdev.dk_geom.dg_secperunit /
	    (dksc->sc_dkdev.dk_geom.dg_nsectors * dksc->sc_dkdev.dk_geom.dg_ntracks);
	if (dksc->sc_dkdev.dk_geom.dg_ncylinders == 0)
		dksc->sc_dkdev.dk_geom.dg_ncylinders = 1;
	dk_attach(dksc);
	dksc->sc_flags |= DKF_INITED;
	disk_attach(&dksc->sc_dkdev);
	bufq_alloc(&dksc->sc_bufq, "fcfs", 0);
	disk_set_info(sc->dev, &dksc->sc_dkdev, "Virtio Block Device");
	sc->blk_disk = &dksc->sc_dkdev;
	dk = &dksc->sc_dkdev;
	sc->blk_attached = 1;
	/* Discover GPT/FFS wedges synchronously so the root device exists before
	 * autoconfiguration finishes (needed when evcore is built into the kernel
	 * and there is no native virtio/ld(4) to hold the root filesystem).
	 * Use the short disk name "evblk0" (<= DK_XNAME_SIZE-1 = 7 chars): the
	 * wedge discovery parses <letters><digits> from dk_name, and the parent
	 * disk's xname must match the block devsw name ("evblk"). */
	strlcpy(dksc->sc_xname, "evblk0", sizeof(dksc->sc_xname));
	{
		extern int dkwedge_autodiscover;
		printf("evcore: evblk0 wedge discover autodiscover=%d\n", dkwedge_autodiscover);
		dkwedge_autodiscover = 1;
	}
	{
		uint8_t sec[512];
		int drc = virtio_blk_read_inst(sc->blk_inst, 1, sec, 512);
		printf("evcore: direct sector1 read rc=%d sig=%.8s\n", drc, (char*)sec);
	}
	dkwedge_discover(dk);
	printf("evcore: evblk0 wedge discover done, dk_nwedges=%u dk_name=%s\n", dk->dk_nwedges, dk->dk_name);
	/* create /dev/evio_blk0{,d} nodes and discover wedges (GPT/FFS) */
	{
		static const char partname[] = "abcdefghijklmnop";
		int i;
		char path[32];
		dev_t dev;

		for (i = 0; i < MAXPARTITIONS; i++) {
			dev = MAKEDISKDEV(evio_blk_bmajor, 0, i);
			snprintf(path, sizeof(path), "/dev/evio-blk0%c", partname[i]);
			(void)do_sys_unlink(path, UIO_SYSSPACE);
			(void)do_sys_mknod(curlwp, path,
			    S_IFBLK | 0640, dev, UIO_SYSSPACE);
			snprintf(path, sizeof(path), "/dev/revio-blk0%c", partname[i]);
			(void)do_sys_unlink(path, UIO_SYSSPACE);
			(void)do_sys_mknod(curlwp, path,
			    S_IFCHR | 0640, dev, UIO_SYSSPACE);
		}
	}
	/* Partition discovery is deferred to a kthread; see evio_blk_disc_thread. */

	printf("evcore: virtio-blk /dev/evio-blk0d cap=%llu bs=%u inst=%d\n",
	    (unsigned long long)cap, bs, inst);
	return (0);
}

static void
evio_blk_detach(struct evcore_softc *sc)
{
	struct dk_softc *dksc = &sc->blk_dk;

	if (sc->blk_attached) {
		sc->blk_attached = 0;
		dkwedge_delall(&dksc->sc_dkdev);
		__asm__ __volatile__("mfence" ::: "memory");
	}
	if (dksc->sc_bufq != NULL) {
		dk_drain(dksc);
		bufq_free(dksc->sc_bufq);
		dksc->sc_bufq = NULL;
	}
	if (sc->blk_disk != NULL) {
		disk_detach(sc->blk_disk);
		disk_destroy(sc->blk_disk);
		sc->blk_disk = NULL;
	}
	if (evio_blk_pdev != NULL) {
		(void)config_detach(evio_blk_pdev, DETACH_QUIET);
		evio_blk_pdev = NULL;
	}
	dk_detach(dksc);
	mutex_destroy(&sc->blk_mutex);
	if (sc->blk_inst >= 0) {
		virtio_blk_shutdown_inst(sc->blk_inst);
		sc->blk_inst = -1;
	}
	ev_unmap_bars(sc);
}

/* ---- real virtio-net network interface (ifnet) ---- */

static int
evio_net_init(struct ifnet *ifp)
{
	struct evcore_softc *sc = ifp->if_softc;

	ifp->if_flags |= IFF_RUNNING;
	if (virtio_net_link_up_inst(sc->net_inst))
		if_link_state_change(ifp, LINK_STATE_UP);
	else
		if_link_state_change(ifp, LINK_STATE_DOWN);
	return (0);
}

static void
evio_net_stop(struct ifnet *ifp, int disable)
{
	(void)disable;
	ifp->if_flags &= ~IFF_RUNNING;
}

static int
evio_net_transmit(struct ifnet *ifp, struct mbuf *m)
{
	struct evcore_softc *sc = ifp->if_softc;
	uint8_t *buf;
	int len, rc;

	if (sc == NULL || sc->net_inst < 0 ||
	    (ifp->if_flags & IFF_RUNNING) == 0) {
		if_statinc(ifp, if_oerrors);
		m_freem(m);
		return (ENXIO);
	}
	if (m->m_next != NULL) {
		m = m_defrag(m, M_NOWAIT);
		if (m == NULL) {
			if_statinc(ifp, if_oerrors);
			return (ENOBUFS);
		}
	}
	len = m->m_len;
	if (len < ETHER_HDR_LEN) {
		if_statinc(ifp, if_oerrors);
		m_freem(m);
		return (0);
	}
	if (len < ETHER_MIN_LEN) {
		buf = kmem_alloc(ETHER_MIN_LEN, KM_NOSLEEP);
		if (buf != NULL) {
			memset(buf, 0, ETHER_MIN_LEN);
			m_copydata(m, 0, len, buf);
			mutex_enter(&sc->net_mutex);
			rc = virtio_net_tx_inst(sc->net_inst, buf, ETHER_MIN_LEN);
			mutex_exit(&sc->net_mutex);
			kmem_free(buf, ETHER_MIN_LEN);
			len = ETHER_MIN_LEN;
		} else {
			rc = -1;
		}
	} else {
		mutex_enter(&sc->net_mutex);
		rc = virtio_net_tx_inst(sc->net_inst,
		    (const uint8_t *)mtod(m, void *), len);
		mutex_exit(&sc->net_mutex);
	}
	if (rc < 0)
		if_statinc(ifp, if_oerrors);
	else {
		if_statinc(ifp, if_opackets);
		if_statadd(ifp, if_obytes, len);
	}
	m_freem(m);
	return (0);
}

static int
evio_net_ioctl(struct ifnet *ifp, u_long cmd, void *data)
{
	return (ether_ioctl(ifp, cmd, data));
}

static void
evio_net_rx_thread(void *arg)
{
	struct evcore_softc *sc = arg;
	struct ifnet *ifp = &sc->net_ec.ec_if;
	uint8_t *buf;

	buf = kmem_alloc(2048, KM_SLEEP);
	while (!sc->net_stop) {
		if ((ifp->if_flags & IFF_RUNNING) != 0) {
			for (;;) {
				struct mbuf *m;
				int n;

				mutex_enter(&sc->net_mutex);
				n = virtio_net_rx_inst(sc->net_inst, buf, 2048);
				mutex_exit(&sc->net_mutex);
				if (n <= 0)
					break;
				m = m_getcl(M_NOWAIT, MT_DATA, M_PKTHDR);
				if (m == NULL) {
					if_statinc(ifp, if_iqdrops);
					continue;
				}
				m_copyback(m, 0, n, buf);
				m->m_pkthdr.len = n;
				m_set_rcvif(m, ifp);
				if_percpuq_enqueue(ifp->if_percpuq, m);
			}
			{
				int up = virtio_net_link_up_inst(sc->net_inst);
				if (up && ifp->if_link_state != LINK_STATE_UP)
					if_link_state_change(ifp, LINK_STATE_UP);
				else if (!up && ifp->if_link_state != LINK_STATE_DOWN)
					if_link_state_change(ifp, LINK_STATE_DOWN);
			}
		}
		kpause("evio-net", false, 1, NULL);
	}
	kmem_free(buf, 2048);
	sc->net_done = 1;
	kthread_exit(0);
}

static int
evio_net_attach(struct evcore_softc *sc, struct BarMap *bars)
{
	struct ifnet *ifp = &sc->net_ec.ec_if;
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
	    (mac[0] | mac[1] | mac[2] | mac[3] | mac[4] | mac[5]) == 0) {
		mac[0] = 0x52; mac[1] = 0x54; mac[2] = 0x00;
		mac[3] = 0x12; mac[4] = 0x34; mac[5] = (uint8_t)(0x50 + inst);
	}
	mutex_init(&sc->net_mutex, MUTEX_DEFAULT, IPL_NET);
	ifp->if_softc = sc;
	if_initname(ifp, "evio-net", 0);
	ifp->if_flags = IFF_BROADCAST | IFF_SIMPLEX | IFF_MULTICAST;
	ifp->if_baudrate = 1000000000;
	ifp->if_init = evio_net_init;
	ifp->if_stop = evio_net_stop;
	ifp->if_transmit = evio_net_transmit;
	ifp->if_ioctl = evio_net_ioctl;
	IFQ_SET_READY(&ifp->if_snd);
	sc->net_ec.ec_capabilities |= ETHERCAP_VLAN_MTU;
	if_attach(ifp);
	if_deferred_start_init(ifp, NULL);
	ether_ifattach(ifp, mac);
	/* Minimal /dev/bpf* nodes so dhcpcd/ping work in the small userland. */
	{
		char path[32];
		int bi, mrc;

		for (bi = 0; bi < 4; bi++) {
			snprintf(path, sizeof(path), "/dev/bpf%d", bi);
			(void)do_sys_unlink(path, UIO_SYSSPACE);
			(void)do_sys_mknod(curlwp, path, S_IFCHR | 0666,
			    makedev(23, bi), UIO_SYSSPACE);
		}
	}
	sc->net_attached = 1;
	sc->net_stop = 0;
	sc->net_done = 0;
	if (kthread_create(PRI_NONE, 0, NULL, evio_net_rx_thread, sc, &sc->net_lwp,
	    "evio-net") != 0) {
		sc->net_attached = 0;
		ether_ifdetach(ifp);
		if_detach(ifp);
		if_free(ifp);
		mutex_destroy(&sc->net_mutex);
		virtio_net_shutdown_inst(inst);
		sc->net_inst = -1;
		return (ENOMEM);
	}
	printf("evcore: virtio-net %s mac=%s inst=%d\n", ifp->if_xname,
	    ether_sprintf(mac), inst);
	return (0);
}

static void
evio_net_detach(struct evcore_softc *sc)
{
	int i;

	sc->net_stop = 1;
	for (i = 0; i < 200 && !sc->net_done && sc->net_lwp != NULL; i++)
		kpause("evio-netw", false, 1, NULL);
	if (sc->net_attached) {
		struct ifnet *ifp = &sc->net_ec.ec_if;

		sc->net_attached = 0;
		ether_ifdetach(ifp);
		if_detach(ifp);
		if_free(ifp);
	}
	if (sc->net_inst >= 0) {
		virtio_net_shutdown_inst(sc->net_inst);
		sc->net_inst = -1;
	}
	mutex_destroy(&sc->net_mutex);
	ev_unmap_bars(sc);
}

/* ---- polling kthread ---- */

static void
evcore_poll_thread(void *arg)
{
	struct evcore_softc *sc = arg;

	/* The module attaches at boot before rootvnode is set; EVRP file ops walk from it. */
	while (!sc->stopped && rootvnode == NULL)
		kpause("evcorer", false, MAX(1, mstohz(10)), NULL);
	for (;;) {
		mutex_enter(&sc->lock);
		if (sc->stopped) {
			cv_broadcast(&sc->cv);
			mutex_exit(&sc->lock);
			break;
		}
		mutex_exit(&sc->lock);
		if (sc->rpc_evio) {
			(void)evio_channel_poll();
			(void)virtio_rpc_poll_evio();
		} else {
			virtio_serial_poll();
			(void)virtio_rpc_poll();
		}
		if (evcore_shutdown_mode >= 0) {
			delay(200000);
			kern_reboot(evcore_shutdown_mode == 2 ? RB_AUTOBOOT :
			    (evcore_shutdown_mode == 1 ? RB_HALT : RB_POWERDOWN), NULL);
		}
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
	sc->dma_off = 0;
	return (0);
}


/* ---- module glue ---- */

struct evcore_find_arg {
	struct pci_attach_args *out;
	uint16_t product;
	int skip;		/* number of matching devices to skip */
};

static int
evcore_find_pci(void *cookie, const struct pci_attach_args *pa)
{
	struct evcore_find_arg *arg = cookie;

	if (PCI_VENDOR(pa->pa_id) != PCI_VENDOR_QUMRANET)
		return (0);
	if (PCI_PRODUCT(pa->pa_id) != arg->product &&
	    !(arg->product == 0x1041 && PCI_PRODUCT(pa->pa_id) == 0x1000))
		return (0);
	if (arg->skip > 0) {
		arg->skip--;
		return (0);
	}
	*arg->out = *pa;
	return (1);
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

			KERNEL_LOCK(1, NULL);
			pg = uvm_pagealloc(NULL, 0, NULL, UVM_PGA_ZERO);
			KERNEL_UNLOCK_ONE(NULL);
			if (pg == NULL)
				break;
			pfn = (uint32_t)(VM_PAGE_TO_PHYS(pg) >> PAGE_SHIFT);
			if (virtio_balloon_inflate(&pfn, 1) != 1) {
				KERNEL_LOCK(1, NULL);
				uvm_pagefree(pg);
				KERNEL_UNLOCK_ONE(NULL);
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
			KERNEL_LOCK(1, NULL);
			uvm_pagefree(pg);
			KERNEL_UNLOCK_ONE(NULL);
		}
		kpause("evballoon", false, mstohz(100), NULL);
	}
	sc->balloon_done = 1;
	sc->balloon_lwp = NULL;
	kthread_exit(0);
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
ev_wskbd_ioctl(void *cookie, u_long cmd, void *data, int flag, struct lwp *l)
{
	(void)cookie; (void)cmd; (void)data; (void)flag; (void)l;
	return (0);
}

static const struct wskbd_accessops ev_wskbd_accessops = {
	ev_wskbd_enable,
	ev_wskbd_set_leds,
	ev_wskbd_ioctl,
};

static struct evcore_softc evinput2_sc;

static int
evcore_input_inst(struct evcore_softc *sc)
{
	return (sc == &evinput2_sc) ? 1 : 0;
}

static void
evcore_input_thread(void *arg)
{
	struct evcore_softc *sc = arg;
	uint8_t ev[8];
	int inst = evcore_input_inst(sc);

	while (!sc->input_stop) {
		int n = virtio_input_read_inst(inst, ev);
		if (n == 1) {
			uint16_t ty = (uint16_t)(ev[0] | (ev[1] << 8));
			uint16_t code = (uint16_t)(ev[2] | (ev[3] << 8));
			uint32_t val = (uint32_t)(ev[4] | (ev[5] << 8) |
			    (ev[6] << 16) | ((uint32_t)ev[7] << 24));
			if (ty == 1 && sc->wskbd != NULL) { /* EV_KEY */
				u_int wtype = val ? WSCONS_EVENT_KEY_DOWN :
				    WSCONS_EVENT_KEY_UP;
				KERNEL_LOCK(1, NULL);
				wskbd_input(sc->wskbd, wtype, (int)code);
				KERNEL_UNLOCK_ONE(NULL);
			}
		} else {
			kpause("evinput", false, mstohz(2), NULL);
		}
	}
	sc->input_done = 1;
	sc->input_lwp = NULL;
	kthread_exit(0);
}

static int
evcore_input_attach(struct evcore_softc *sc)
{
	struct wskbddev_attach_args a;
	device_t parent = NULL;
	device_t kbd;

	/* config_found() needs a parent whose cfdriver has the "wskbddev"
	 * interface attribute; the wskbd cfdata is normally attached at pckbd
	 * (pspec parent "pckbd").  Fall back to ukbd/adbkbd if present. */
	parent = device_find_by_driver_unit("pckbd", 0);
	if (parent == NULL)
		parent = device_find_by_driver_unit("ukbd", 0);
	if (parent == NULL) {
		printf("evcore: no pckbd/ukbd parent for wskbd attach\n");
		return (-1);
	}
	memset(&a, 0, sizeof(a));
	a.console = 0;
	a.keymap = &pckbd_keymapdata;
	a.accessops = &ev_wskbd_accessops;
	a.accesscookie = sc;
	kbd = config_found(parent, &a, wskbddevprint,
	    CFARGS(.iattr = "wskbddev"));
	if (kbd == NULL) {
		printf("evcore: config_found(wskbd) failed\n");
		return (-1);
	}
	sc->wskbd = kbd;
	sc->input_stop = 0;
	sc->input_done = 0;
	if (kthread_create(PRI_NONE, 0, NULL, evcore_input_thread, sc,
	    &sc->input_lwp, "evinput") != 0) {
		printf("evcore: kthread_create(evinput) failed\n");
		sc->wskbd = NULL;
		return (-1);
	}
	printf("evcore: virtio-input registered as wskbd (%s)\n",
	    device_xname(kbd));
	return (0);
}

/* ---- native virtio-snd -> audio(4) ---- */

struct evcore_snd_state {
	struct evcore_softc *sc;
	int stream_id;
	kmutex_t lock;		/* audio thread lock */
	kmutex_t st_lock;	/* our state lock */
	kcondvar_t cv;
	kmutex_t intr_lock;
	kmutex_t vio_lock;
	void *start;
	void *end;
	int blksize;
	void (*intr)(void *);
	void *intrarg;
	u_int rate;
	u_int channels;
	u_int fmt_code;
	u_int rate_code;
	u_int pos;
	u_int swvol;
	volatile int running;
	volatile int stop;
	lwp_t *lwp;
	int done;
	uint8_t *tmp;
};

/* Pseudo parent device providing the "audiobus" interface attribute so that
 * audio_attach_mi() can match the `audio* at audiobus?' cfdata. */
static const struct cfiattrdata evcore_audiobus_iattrdata = {
	"audiobus", 0, {
		{ NULL, NULL, 0 }
	}
};
static const struct cfiattrdata * const evcore_snd_attrs[] = {
	&evcore_audiobus_iattrdata, NULL
};
CFDRIVER_DECL(evcore_snd, DV_DULL, evcore_snd_attrs);

static int
evcore_snd_match(device_t parent, cfdata_t cf, void *aux)
{
	(void)parent; (void)cf; (void)aux;
	return (1);
}

static void
evcore_snd_attach_pdev(device_t parent, device_t self, void *aux)
{
	(void)parent; (void)self; (void)aux;
}

static int
evcore_snd_detach_pdev(device_t self, int flags)
{
	(void)self; (void)flags;
	return (0);
}

CFATTACH_DECL3_NEW(evcore_snd, 0, evcore_snd_match, evcore_snd_attach_pdev,
    evcore_snd_detach_pdev, NULL, NULL, NULL, 0);

static struct cfdata evcore_snd_cfdata;

static u_int
evsnd_rate_code(u_int rate)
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

static u_int
evsnd_fmt_code(u_int enc, u_int precision)
{
	if (enc != AUDIO_ENCODING_SLINEAR_LE && enc != AUDIO_ENCODING_SLINEAR_NE)
		return (5);
	switch (precision) {
	case 8: return (3);
	case 16: return (5);
	case 32: return (17);
	default: return (5);
	}
}

static const struct audio_format evsnd_formats[] = {
	{
		.mode = AUMODE_PLAY,
		.encoding = AUDIO_ENCODING_SLINEAR_LE,
		.validbits = 16,
		.precision = 16,
		.channels = 2,
		.channel_mask = AUFMT_STEREO,
		.frequency_type = 1,
		.frequency = { 48000 },
	},
};

static int
evsnd_query_format(void *opaque, audio_format_query_t *afp)
{
	(void)opaque;
	return (audio_query_format(evsnd_formats,
	    __arraycount(evsnd_formats), afp));
}

static int
evsnd_set_format(void *opaque, int setmode,
    const audio_params_t *play, const audio_params_t *rec,
    audio_filter_reg_t *pfil, audio_filter_reg_t *rfil)
{
	struct evcore_snd_state *ss = opaque;

	(void)setmode; (void)rec; (void)rfil;
	if (play != NULL) {
		ss->rate = play->sample_rate;
		ss->channels = play->channels;
		ss->fmt_code = evsnd_fmt_code(play->encoding, play->precision);
		ss->rate_code = evsnd_rate_code(play->sample_rate);
	}
	if (pfil != NULL) {
		pfil->codec = NULL;
		pfil->context = NULL;
	}
	return (0);
}

static int
evsnd_round_blocksize(void *opaque, int blksize, int mode,
    const audio_params_t *param)
{
	(void)opaque; (void)mode; (void)param;
	if (blksize > 7680)
		blksize = 7680;
	blksize &= ~3;
	if (blksize < 64)
		blksize = 64;
	return (blksize);
}

static int
evsnd_commit_settings(void *opaque)
{
	(void)opaque;
	return (0);
}

static int
evsnd_halt_output(void *opaque)
{
	struct evcore_snd_state *ss = opaque;

	mutex_enter(&ss->st_lock);
	ss->running = 0;
	cv_broadcast(&ss->cv);
	mutex_exit(&ss->st_lock);
	mutex_enter(&ss->vio_lock);
	(void)virtio_snd_pcm_start_inst(0, ss->stream_id, 0);
	mutex_exit(&ss->vio_lock);
	return (0);
}

static int
evsnd_halt_input(void *opaque)
{
	(void)opaque;
	return (0);
}

static int
evsnd_getdev(void *opaque, struct audio_device *ret)
{
	(void)opaque;
	strlcpy(ret->name, "Easy Hypervisor virtio-snd", sizeof(ret->name));
	strlcpy(ret->version, osrelease, sizeof(ret->version));
	strlcpy(ret->config, "virtio-snd", sizeof(ret->config));
	return (0);
}

static int
evsnd_set_port(void *opaque, mixer_ctrl_t *mc)
{
	struct evcore_snd_state *ss = opaque;

	if (mc->dev == 2) {
		if (mc->un.value.num_channels != 1)
			return (EINVAL);
		ss->swvol = mc->un.value.level[AUDIO_MIXER_LEVEL_MONO];
		return (0);
	}
	return (ENXIO);
}

static int
evsnd_get_port(void *opaque, mixer_ctrl_t *mc)
{
	struct evcore_snd_state *ss = opaque;

	if (mc->dev == 2) {
		if (mc->un.value.num_channels != 1)
			return (EINVAL);
		mc->un.value.level[AUDIO_MIXER_LEVEL_MONO] = ss->swvol;
		return (0);
	}
	return (ENXIO);
}

static int
evsnd_query_devinfo(void *opaque, mixer_devinfo_t *di)
{
	struct evcore_snd_state *ss = opaque;

	(void)ss;
	switch (di->index) {
	case 0: /* output class */
		di->mixer_class = 0;
		strcpy(di->label.name, AudioCoutputs);
		di->type = AUDIO_MIXER_CLASS;
		di->next = di->prev = AUDIO_MIXER_LAST;
		return (0);
	case 2: /* output master volume */
		di->mixer_class = 0;
		strcpy(di->label.name, AudioNmaster);
		di->type = AUDIO_MIXER_VALUE;
		di->next = di->prev = AUDIO_MIXER_LAST;
		di->un.v.num_channels = 1;
		strcpy(di->un.v.units.name, AudioNvolume);
		return (0);
	}
	return (ENXIO);
}

static void *
evsnd_allocm(void *opaque, int direction, size_t size)
{
	(void)opaque; (void)direction;
	return (kmem_alloc(size, KM_SLEEP));
}

static void
evsnd_freem(void *opaque, void *addr, size_t size)
{
	(void)opaque;
	if (addr != NULL)
		kmem_free(addr, size);
}

static size_t
evsnd_round_buffersize(void *opaque, int direction, size_t size)
{
	(void)opaque; (void)direction;
	return (size);
}

static int
evsnd_get_props(void *opaque)
{
	(void)opaque;
	return (AUDIO_PROP_PLAYBACK);
}

static void
evsnd_get_locks(void *opaque, kmutex_t **intr, kmutex_t **thread)
{
	struct evcore_snd_state *ss = opaque;

	*intr = &ss->intr_lock;
	*thread = &ss->lock;
}

static void
evsnd_thread(void *arg)
{
	struct evcore_snd_state *ss = arg;
	u_int ring_bytes, frame_bytes;
	int blksize, ms;

	while (1) {
		mutex_enter(&ss->st_lock);
		while (!ss->running && !ss->stop)
			cv_wait(&ss->cv, &ss->st_lock);
		if (ss->stop) {
			mutex_exit(&ss->st_lock);
			break;
		}
		blksize = ss->blksize;
		ring_bytes = (u_int)((uint8_t *)ss->end -
		    (uint8_t *)ss->start);
		if (blksize <= 0 || blksize > 32768 ||
		    (u_int)blksize > ring_bytes) {
			mutex_exit(&ss->st_lock);
			kpause("evsndw", false, mstohz(1), NULL);
			continue;
		}
		if (ss->pos + (u_int)blksize > ring_bytes)
			ss->pos = 0;
		memcpy(ss->tmp, (uint8_t *)ss->start + ss->pos,
		    (size_t)blksize);
		ss->pos += (u_int)blksize;
		if (ss->pos >= ring_bytes)
			ss->pos = 0;
		mutex_exit(&ss->st_lock);

		mutex_enter(&ss->vio_lock);
		(void)virtio_snd_pcm_write_inst(0, ss->stream_id, ss->tmp,
		    (size_t)blksize);
		mutex_exit(&ss->vio_lock);

		mutex_enter(&ss->intr_lock);
		if (ss->intr != NULL)
			ss->intr(ss->intrarg);
		mutex_exit(&ss->intr_lock);

		frame_bytes = ss->channels * 2;
		if (frame_bytes == 0)
			frame_bytes = 4;
		if (ss->rate == 0)
			ss->rate = 48000;
		ms = (int)((uint64_t)blksize * 1000ULL /
		    ((uint64_t)frame_bytes * ss->rate));
		kpause("evsnd", false, MAX(1, mstohz(ms)), NULL);
	}
	ss->done = 1;
	ss->lwp = NULL;
	kthread_exit(0);
}

static int
evsnd_trigger_output(void *opaque, void *start, void *end, int blksize,
    void (*intr)(void *), void *intrarg, const audio_params_t *param)
{
	struct evcore_snd_state *ss = opaque;
	u_int buffer_bytes;
	int rc;

	ss->start = start;
	ss->end = end;
	ss->blksize = blksize;
	ss->intr = intr;
	ss->intrarg = intrarg;
	if (param != NULL) {
		ss->rate = param->sample_rate;
		ss->channels = param->channels;
		ss->fmt_code = evsnd_fmt_code(param->encoding,
		    param->precision);
		ss->rate_code = evsnd_rate_code(param->sample_rate);
	}
	buffer_bytes = (u_int)((uint8_t *)end - (uint8_t *)start);
	if (ss->lwp == NULL) {
		ss->done = 0;
		rc = kthread_create(PRI_NONE, 0, NULL, evsnd_thread, ss,
		    &ss->lwp, "evsnd");
		if (rc != 0) {
			printf("evcore: kthread_create(evsnd) failed %d\n", rc);
			return (ENOMEM);
		}
	}
	mutex_enter(&ss->vio_lock);
	rc = virtio_snd_pcm_setup_inst(0, ss->stream_id, buffer_bytes,
	    (u_int)blksize, (u_char)ss->channels, (u_char)ss->fmt_code,
	    (u_char)ss->rate_code);
	if (rc == 0)
		rc = virtio_snd_pcm_start_inst(0, ss->stream_id, 1);
	mutex_exit(&ss->vio_lock);
	if (rc != 0)
		return (EIO);
	mutex_enter(&ss->st_lock);
	ss->pos = 0;
	ss->running = 1;
	cv_broadcast(&ss->cv);
	mutex_exit(&ss->st_lock);
	return (0);
}

static int
evsnd_trigger_input(void *opaque, void *start, void *end, int blksize,
    void (*intr)(void *), void *intrarg, const audio_params_t *param)
{
	(void)opaque; (void)start; (void)end; (void)blksize;
	(void)intr; (void)intrarg; (void)param;
	return (EINVAL);
}

static const struct audio_hw_if evsnd_hw_if = {
	.query_format = evsnd_query_format,
	.set_format = evsnd_set_format,
	.round_blocksize = evsnd_round_blocksize,
	.commit_settings = evsnd_commit_settings,
	.halt_output = evsnd_halt_output,
	.halt_input = evsnd_halt_input,
	.getdev = evsnd_getdev,
	.set_port = evsnd_set_port,
	.get_port = evsnd_get_port,
	.query_devinfo = evsnd_query_devinfo,
	.allocm = evsnd_allocm,
	.freem = evsnd_freem,
	.round_buffersize = evsnd_round_buffersize,
	.get_props = evsnd_get_props,
	.trigger_output = evsnd_trigger_output,
	.trigger_input = evsnd_trigger_input,
	.get_locks = evsnd_get_locks,
};

static int
evcore_snd_init_pseudo(void)
{
	int error;

	error = config_cfdriver_attach(&evcore_snd_cd);
	if (error != 0)
		return (error);
	error = config_cfattach_attach(evcore_snd_cd.cd_name,
	    &evcore_snd_ca);
	if (error != 0) {
		config_cfdriver_detach(&evcore_snd_cd);
		return (error);
	}
	return (0);
}

static void
evcore_snd_fini_pseudo(void)
{
	(void)config_cfattach_detach(evcore_snd_cd.cd_name, &evcore_snd_ca);
	(void)config_cfdriver_detach(&evcore_snd_cd);
}

static int
evcore_snd_attach(struct evcore_softc *sc, struct BarMap *bars)
{
	struct evcore_snd_state *ss;
	uint32_t streams = 0, feats = 0, chmin = 0, chmax = 0;
	uint64_t formats = 0, rates = 0;
	uint8_t dir = 0;
	device_t adev;
	u_int i;
	int found = 0;

	if (virtio_snd_init_pci_inst(0, &sc->hal, bars) != 0)
		return (-1);
	virtio_snd_counts_inst(0, NULL, &streams, NULL, NULL);
	for (i = 0; i < streams && i < 8; i++) {
		dir = 0;
		if (virtio_snd_pcm_info_inst(0, i, &dir, &feats, &formats, &rates,
		    (uint8_t *)&chmin, (uint8_t *)&chmax) == 0 && dir == 0) {
			found = 1;
			break;
		}
	}
	if (!found) {
		virtio_snd_shutdown_inst(0);
		return (-1);
	}
	ss = kmem_zalloc(sizeof(*ss), KM_SLEEP);
	ss->sc = sc;
	ss->stream_id = (int)i;
	ss->rate = 48000;
	ss->channels = 2;
	ss->fmt_code = 5;
	ss->rate_code = 7;
	ss->swvol = 255;
	mutex_init(&ss->lock, MUTEX_DEFAULT, IPL_NONE);
	mutex_init(&ss->st_lock, MUTEX_DEFAULT, IPL_NONE);
	mutex_init(&ss->intr_lock, MUTEX_DEFAULT, IPL_SOFTCLOCK);
	mutex_init(&ss->vio_lock, MUTEX_DEFAULT, IPL_NONE);
	cv_init(&ss->cv, "evsnd");
	ss->tmp = kmem_alloc(32768, KM_SLEEP);
	sc->snd_ss = ss;

	memset(&evcore_snd_cfdata, 0, sizeof(evcore_snd_cfdata));
	evcore_snd_cfdata.cf_name = evcore_snd_cd.cd_name;
	evcore_snd_cfdata.cf_atname = evcore_snd_cd.cd_name;
	evcore_snd_cfdata.cf_unit = 0;
	evcore_snd_cfdata.cf_fstate = FSTATE_STAR;
	sc->snd_pdev = config_attach_pseudo_acquire(&evcore_snd_cfdata,
	    sc);
	if (sc->snd_pdev == NULL) {
		printf("evcore: cannot attach evcore_snd pseudo device\n");
		goto bad;
	}
	KERNEL_LOCK(1, NULL);
	adev = audio_attach_mi(&evsnd_hw_if, ss, sc->snd_pdev);
	KERNEL_UNLOCK_ONE(NULL);
	if (adev == NULL) {
		printf("evcore: audio_attach_mi failed\n");
		goto bad;
	}
	printf("evcore: virtio-snd registered as audio(4) device (%s)\n",
	    device_xname(adev));
	return (0);

bad:
	sc->snd_ss = NULL;
	if (ss->tmp != NULL)
		kmem_free(ss->tmp, 32768);
	cv_destroy(&ss->cv);
	mutex_destroy(&ss->vio_lock);
	mutex_destroy(&ss->intr_lock);
	mutex_destroy(&ss->st_lock);
	mutex_destroy(&ss->lock);
	kmem_free(ss, sizeof(*ss));
	virtio_snd_shutdown_inst(0);
	return (-1);
}

static void
evcore_snd_detach(struct evcore_softc *sc)
{
	struct evcore_snd_state *ss = sc->snd_ss;

	if (!sc->snd_mode || ss == NULL)
		return;
	mutex_enter(&ss->st_lock);
	ss->running = 0;
	ss->stop = 1;
	cv_broadcast(&ss->cv);
	mutex_exit(&ss->st_lock);
	while (!ss->done && ss->lwp != NULL)
		kpause("evsndw", false, mstohz(1), NULL);
	(void)virtio_snd_pcm_start_inst(0, ss->stream_id, 0);
	(void)virtio_snd_pcm_release_inst(0, ss->stream_id);
	virtio_snd_shutdown_inst(0);
	if (ss->tmp != NULL)
		kmem_free(ss->tmp, 32768);
	cv_destroy(&ss->cv);
	mutex_destroy(&ss->vio_lock);
	mutex_destroy(&ss->intr_lock);
	mutex_destroy(&ss->lock);
	kmem_free(ss, sizeof(*ss));
	sc->snd_ss = NULL;
	sc->snd_mode = 0;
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
	{
		pcireg_t cs = pci_conf_read(pa->pa_pc, pa->pa_tag,
		    PCI_COMMAND_STATUS_REG);

		cs |= PCI_COMMAND_MASTER_ENABLE | PCI_COMMAND_MEM_ENABLE |
		    PCI_COMMAND_IO_ENABLE;
		pci_conf_write(pa->pa_pc, pa->pa_tag, PCI_COMMAND_STATUS_REG, cs);
	}
	sc->blk_inst = -1;
	sc->net_inst = -1;
	sc->blk_attached = 0;
	sc->net_attached = 0;
	mutex_init(&sc->lock, MUTEX_DEFAULT, IPL_NONE);
	cv_init(&sc->cv, "evcore");

	vid = pci_conf_read(pa->pa_pc, pa->pa_tag, PCI_ID_REG) & 0xffff;
	did = (pci_conf_read(pa->pa_pc, pa->pa_tag, PCI_ID_REG) >> 16) & 0xffff;
	if (vid != 0x1af4 || (did < 0x1040 && did != 0x1000) || did > 0x107f)
		return;

	if (ev_map_bars(sc) != 0)
		goto fail;
	if (ev_alloc_dma(sc) != 0)
		goto fail;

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
		bars.bases[i] = (size_t)sc->bars[i].va;

	if (did == 0x1042) {
		rc = evio_blk_attach(sc, &bars);
		if (rc != 0) {
			ev_unmap_bars(sc);
			if (sc->dmamap != NULL)
				bus_dmamap_destroy(sc->dmat, sc->dmamap);
			cv_destroy(&sc->cv);
			mutex_destroy(&sc->lock);
			return;
		}
		sc->attached = 1;
		sc->blk_mode = 1;
		return;
	}
	if (did == 0x1044) {
		struct EvRngTest t;
		uint8_t rnd[64];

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
		 * entropy pool with a native rnd(4) source. */
		if (virtio_rng_init_pci_inst(0, &sc->hal, &bars) == 0) {
			int n = virtio_rng_read_inst(0, rnd, sizeof(rnd));
			if (n > 0) {
				rnd_attach_source(&sc->rnd_source, "virtio-rng",
				    RND_TYPE_RNG, RND_FLAG_DEFAULT);
				rnd_add_data_sync(&sc->rnd_source, rnd, (uint32_t)n,
				    (uint32_t)n * NBBY);
				sc->rng_mode = 1;
				printf("evcore: virtio-rng registered as rnd(4) source (%d bytes)\n", n);
			} else {
				virtio_rng_shutdown_inst(0);
			}
		}
		ev_unmap_bars(sc);
		if (sc->dmamap != NULL)
			bus_dmamap_destroy(sc->dmat, sc->dmamap);
		cv_destroy(&sc->cv);
		mutex_destroy(&sc->lock);
		sc->attached = 1;
		return;
	}
	if (did == 0x1045) {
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
			sc->balloon_stop = 0;
			sc->balloon_done = 0;
			sc->balloon_npages = 0;
			if (kthread_create(PRI_NONE, 0, NULL, evcore_balloon_thread, sc,
			    &sc->balloon_lwp, "evballoon") == 0) {
				sc->attached = 1;
				sc->balloon_mode = 1;
				printf("evcore: virtio-balloon registered as native balloon device\n");
				return;
			}
			virtio_balloon_shutdown();
		}
		ev_unmap_bars(sc);
		if (sc->dmamap != NULL)
			bus_dmamap_destroy(sc->dmat, sc->dmamap);
		cv_destroy(&sc->cv);
		mutex_destroy(&sc->lock);
		sc->attached = 1;
		return;
	}
	if (did == 0x1041 || did == 0x1000) {
		rc = evio_net_attach(sc, &bars);
		if (rc != 0) {
			ev_unmap_bars(sc);
			if (sc->dmamap != NULL)
				bus_dmamap_destroy(sc->dmat, sc->dmamap);
			cv_destroy(&sc->cv);
			mutex_destroy(&sc->lock);
			return;
		}
		sc->attached = 1;
		sc->net_mode = 1;
		return;
	}
	if (did == 0x1052) {
		struct EvInputTest t;
		int inst = evcore_input_inst(sc);

		ev_input_selftest(&sc->hal, &bars, &t);
		if (t.init_rc != 0) {
			printf("evcore: virtio_input_init_pci failed rc=%d\n", t.init_rc);
			goto fail;
		}
		printf("evcore: input name=\"%s\" has_key=%d feats=0x%llx\n",
		    t.name, t.has_key, (unsigned long long)t.feats);
		printf(t.pass ? "evcore: INPUT_TEST PASS\n" : "evcore: INPUT_TEST FAIL\n");
		/* Re-init after the selftest shut the device down and keep the BAR
		 * mappings + DMA region: the evinput kthread polls the device. */
		if (virtio_input_init_pci_inst(inst, &sc->hal, &bars) == 0) {
			sc->attached = 1;
			sc->input_mode = 1;
			return;
		}
		ev_unmap_bars(sc);
		if (sc->dmamap != NULL)
			bus_dmamap_destroy(sc->dmat, sc->dmamap);
		cv_destroy(&sc->cv);
		mutex_destroy(&sc->lock);
		sc->attached = 1;
		return;
	}
	if (did == 0x106a) {
		struct EvEvioTest t;

		if (evcore_rpc_evio_mode) {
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
			rc = virtio_rpc_init(&evcore_ops, (const uint8_t *)"netbsd",
			    (const uint8_t *)"fileos-netbsd-1");
			if (rc != 0) {
				printf("evcore: virtio_rpc_init failed rc=%d\n", rc);
				goto fail;
			}
			sc->rpc_evio = 1;
			sc->stopped = 0;
			sc->attached = 1;
			if (kthread_create(PRI_NONE, 0, NULL, evcore_poll_thread, sc,
			    &sc->lwp, "evcore") != 0) {
				printf("evcore: kthread_create failed\n");
				sc->attached = 0;
				goto fail;
			}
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
		ev_unmap_bars(sc);
		sc->evio_mode = 1;
		return;
	}
	if (did == 0x1050) {
		struct EvioGpuTest t;

		ev_gpu_selftest(&sc->hal, &bars, &t);
		if (t.init_rc != 0) {
			printf("evcore: virtio_gpu_init_pci failed rc=%d\n", t.init_rc);
			goto fail;
		}
		printf("evcore: gpu disp=%ux%u fb=%ux%u flush=%d\n",
		    t.disp_w, t.disp_h, t.width, t.height, t.flush_rc);
		printf(t.pass ? "evcore: GPU_TEST PASS\n" : "evcore: GPU_TEST FAIL\n");
		ev_unmap_bars(sc);
		if (sc->dmamap != NULL)
			bus_dmamap_destroy(sc->dmat, sc->dmamap);
		cv_destroy(&sc->cv);
		mutex_destroy(&sc->lock);
		sc->attached = 1;
		sc->gpu_mode = 1;
		return;
	}
	if (did == 0x1059) {
		struct EvSndTest t;

		ev_snd_selftest(&sc->hal, &bars, &t);
		if (t.init_rc != 0) {
			printf("evcore: virtio_snd_init_pci failed rc=%d\n", t.init_rc);
			goto fail;
		}
		printf("evcore: snd streams=%u dir=%u setup=%d play=%d\n",
		    t.streams, t.direction, t.setup_rc, t.play_rc);
		printf(t.pass ? "evcore: SND_TEST PASS\n" : "evcore: SND_TEST FAIL\n");
		if (evcore_snd_attach(sc, &bars) == 0) {
			sc->attached = 1;
			sc->snd_mode = 1;
			return;
		}
		ev_unmap_bars(sc);
		if (sc->dmamap != NULL)
			bus_dmamap_destroy(sc->dmat, sc->dmamap);
		cv_destroy(&sc->cv);
		mutex_destroy(&sc->lock);
		sc->attached = 1;
		sc->snd_mode = 1;
		return;
	}
	if (did == 0x106b) {
		struct EvEvioTest t;

		if (evcore_rpc_evio_mode) {
			ev_unmap_bars(sc);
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
		ev_unmap_bars(sc);
		sc->evio_mode = 1;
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
static struct evcore_softc evio_blk_sc;
static struct evcore_softc evio_net_sc;
static struct evcore_softc evinput_sc;
static struct evcore_softc evballoon_sc;
static struct evcore_softc evrng_sc;
static struct evcore_softc evgpu_sc;
static struct evcore_softc evsnd_sc;
static struct evcore_softc evevio_sc;
static struct evcore_softc evshm_sc;
static int evio_blk_have, evio_net_have;

/* Disable MSI-X left enabled by the in-kernel virtio driver before taking over. */
static void
evcore_pci_quiesce(struct pci_attach_args *pa)
{
	int off;
	pcireg_t cmd, ctl;

	/* The core is polled only, so stop the device from raising any interrupt.
	 * Order matters: (1) disable INTx in the command register, (2) mask all
	 * MSI-X vectors, (3) disable the MSI-X capability and any MSI capability.
	 * That way no legacy INTx or pending MSI/MSI-X message can reach the
	 * in-tree driver's handlers after it has been detached. */
	cmd = pci_conf_read(pa->pa_pc, pa->pa_tag, PCI_COMMAND_STATUS_REG);
	cmd |= PCI_COMMAND_MASTER_ENABLE | PCI_COMMAND_MEM_ENABLE |
	    PCI_COMMAND_IO_ENABLE | 0x00000400 /* INTx disable */;
	pci_conf_write(pa->pa_pc, pa->pa_tag, PCI_COMMAND_STATUS_REG, cmd);
	if (pci_get_capability(pa->pa_pc, pa->pa_tag, PCI_CAP_MSIX, &off, NULL)) {
		ctl = pci_conf_read(pa->pa_pc, pa->pa_tag, off + PCI_MSIX_CTL);
		ctl |= 0x00004000;       /* function mask */
		ctl &= ~0x00008000;      /* disable MSI-X */
		pci_conf_write(pa->pa_pc, pa->pa_tag, off + PCI_MSIX_CTL, ctl);
	}
	if (pci_get_capability(pa->pa_pc, pa->pa_tag, PCI_CAP_MSI, &off, NULL)) {
		ctl = pci_conf_read(pa->pa_pc, pa->pa_tag, off + 2);
		ctl &= ~0x0001;          /* disable MSI */
		pci_conf_write(pa->pa_pc, pa->pa_tag, off + 2, ctl);
	}
	pci_conf_write(pa->pa_pc, pa->pa_tag, PCI_COMMAND_STATUS_REG,
	    pci_conf_read(pa->pa_pc, pa->pa_tag, PCI_COMMAND_STATUS_REG));
}

static int evcore_find_nth(uint16_t product, int skip, struct pci_attach_args *pa);

static int
evcore_find_one(uint16_t product, struct pci_attach_args *pa)
{
	return (evcore_find_nth(product, 0, pa));
}

static int
evcore_find_nth(uint16_t product, int skip, struct pci_attach_args *pa)
{
	struct evcore_find_arg fa;

	memset(pa, 0, sizeof(*pa));
	fa.out = pa;
	fa.product = product;
	fa.skip = skip;
	return (pci_find_device1(pa, evcore_find_pci, &fa) != 0);
}

static void
evcore_balloon_detach(struct evcore_softc *sc)
{
	int i;

	if (!sc->balloon_mode)
		return;
	sc->balloon_stop = 1;
	wakeup(&sc->balloon_lwp);
	while (!sc->balloon_done && sc->balloon_lwp != NULL)
		kpause("evbalw", false, mstohz(1), NULL);
	for (i = sc->balloon_npages - 1; i >= 0; i--) {
		struct vm_page *pg = sc->balloon_pages[i];
		uint32_t pfn = (uint32_t)(VM_PAGE_TO_PHYS(pg) >> PAGE_SHIFT);

		(void)virtio_balloon_deflate(&pfn, 1);
		KERNEL_LOCK(1, NULL);
		uvm_pagefree(pg);
		KERNEL_UNLOCK_ONE(NULL);
	}
	sc->balloon_npages = 0;
	virtio_balloon_shutdown();
	sc->balloon_mode = 0;
	sc->attached = 0;
	ev_unmap_bars(sc);
	if (sc->dmamap != NULL)
		bus_dmamap_destroy(sc->dmat, sc->dmamap);
	cv_destroy(&sc->cv);
	mutex_destroy(&sc->lock);
}

static void
evcore_release_native(void)
{
	device_t d;
	int rc;

	/* Our kernel image (EASYFSMOD) has vioif/viocon/viornd/vio9p compiled out,
	 * so only the transitional root disk (ld0/ld1 via virtio_pci) is still bound
	 * by the in-tree driver.  Detach the non-transitional data disk's ld_virtio
	 * child so it cannot compete with our core for the same virtqueue. */
	KERNEL_LOCK(1, NULL);
	d = device_find_by_driver_unit("ld", 1);
	if (d != NULL) {
		rc = config_detach(d, 0);
		printf("evcore: detach ld1 rc=%d\n", rc);
	}
	KERNEL_UNLOCK_ONE(NULL);
}

static int
evcore_modcmd(modcmd_t cmd, void *opaque)
{
	static int found;
	struct pci_attach_args pa;
	int any = 0;

	(void)opaque;
	switch (cmd) {
	case MODULE_CMD_INIT:
		if (evio_blk_devsw_init() != 0) {
			printf("evcore: cannot register evio-blk devsw\n");
			return (EIO);
		}
		if (evio_net_if_init() != 0) {
			evio_blk_devsw_fini();
			return (EIO);
		}
		if (evcore_snd_init_pseudo() != 0) {
			evio_net_if_fini();
			evio_blk_devsw_fini();
			return (EIO);
		}
		found = 1;
		mutex_init(&evcore_dma_lock, MUTEX_DEFAULT, IPL_NONE);
		evcore_release_native();

		/* Serial/EVRP function first: the RPC server lives here. */
		{
			struct pci_attach_args evpa;

			evcore_rpc_evio_mode = 0;
			if (!evcore_find_one(0x1043, &pa) &&
			    evcore_find_one(0x106a, &evpa)) {
				evcore_rpc_evio_mode = 1;
				evcore_pci_quiesce(&evpa);
				evcore_attach(&evcore_sc, &evpa);
				any = 1;
			} else if (evcore_find_one(0x1043, &pa)) {
				evcore_pci_quiesce(&pa);
				evcore_attach(&evcore_sc, &pa);
				any = 1;
			}
		}
		/* Real virtio-blk block device(s). */
		if (evcore_find_one(0x1042, &pa)) {
			evcore_pci_quiesce(&pa);
			evcore_attach(&evio_blk_sc, &pa);
			if (evio_blk_sc.attached)
				evio_blk_have = 1;
			any = 1;
		}
		/* Real virtio-net network interface(s). */
		if (evcore_find_one(0x1041, &pa)) {
			evcore_pci_quiesce(&pa);
			evcore_attach(&evio_net_sc, &pa);
			if (evio_net_sc.attached)
				evio_net_have = 1;
			any = 1;
		}
		/* Remaining virtio devices: self-test only. */
		{
			static const uint16_t test_ids[] = {
				0x1044, 0x1045, 0x1050, 0x1052, 0x1059,
				0x106a, 0x106b,
			};
			for (size_t i = 0; i < sizeof(test_ids) / sizeof(test_ids[0]); i++) {
				if (test_ids[i] == 0x106a && evcore_rpc_evio_mode)
					continue;
				if (evcore_find_one(test_ids[i], &pa)) {
					struct evcore_softc *isp;
					switch (test_ids[i]) {
					case 0x1052: isp = &evinput_sc; break;
					case 0x1045: isp = &evballoon_sc; break;
					case 0x1044: isp = &evrng_sc; break;
					case 0x1050: isp = &evgpu_sc; break;
					case 0x1059: isp = &evsnd_sc; break;
					case 0x106a: isp = &evevio_sc; break;
					case 0x106b: isp = &evshm_sc; break;
					default: isp = &evcore_sc; break;
					}
					evcore_pci_quiesce(&pa);
					evcore_attach(isp, &pa);
					if (test_ids[i] == 0x1052 && isp->input_mode)
						evcore_input_attach(isp);
					any = 1;
				}
			}
			/* Second virtio-input (tablet): register it as a second wskbd. */
			if (evcore_find_nth(0x1052, 1, &pa)) {
				evcore_pci_quiesce(&pa);
				evcore_attach(&evinput2_sc, &pa);
				if (evinput2_sc.input_mode)
					evcore_input_attach(&evinput2_sc);
				any = 1;
			}
		}
		if (!any) {
			printf("evcore: no virtio PCI device\n");
			mutex_destroy(&evcore_dma_lock);
			evio_blk_devsw_fini();
			evio_net_if_fini();
			found = 0;
			return (ENXIO);
		}
		/* When built into the kernel (no native virtio/ld, root on evio-blk0),
		 * make evio-blk the boot device so rootconf() picks its FFS wedge. */
		if (evio_blk_pdev != NULL) {
			extern device_t booted_device;
			extern int booted_partition;
			if (booted_device == NULL) {
				/* Prefer the FFS wedge discovered on evio_blk0 (dk1 on the
				 * fileos GPT layout: dk0=ESP, dk1=root), matching fstab. */
				device_t dkdev = device_find_by_xname("dk1");
				booted_device = (dkdev != NULL) ? dkdev : evio_blk_pdev;
				booted_partition = 0;
			}
		}
		return (0);
	case MODULE_CMD_FINI:
		if (!found)
			return (ENOENT);
		if (evcore_sc.snd_mode)
			evcore_snd_detach(&evcore_sc);
		if (evsnd_sc.snd_mode) {
			evcore_snd_detach(&evsnd_sc);
			evsnd_sc.attached = 0;
		}
		if (evio_blk_have) {
			evio_blk_detach(&evio_blk_sc);
			evio_blk_have = 0;
			evio_blk_sc.attached = 0;
			evio_blk_sc.blk_mode = 0;
		}
		if (evio_net_have) {
			evio_net_detach(&evio_net_sc);
			evio_net_have = 0;
			evio_net_sc.attached = 0;
			evio_net_sc.net_mode = 0;
		}
		if (evinput_sc.input_mode) {
			evinput_sc.input_stop = 1;
			while (!evinput_sc.input_done && evinput_sc.input_lwp != NULL)
				kpause("evinputw", false, mstohz(1), NULL);
			virtio_input_shutdown();
			evinput_sc.input_mode = 0;
			evinput_sc.attached = 0;
		}
		if (evcore_sc.attached) {
			if (evcore_sc.blk_mode) {
				evio_blk_detach(&evcore_sc);
				evcore_sc.blk_mode = 0;
			}
			if (evcore_sc.net_mode) {
				evio_net_detach(&evcore_sc);
				evcore_sc.net_mode = 0;
			}
			if (!evcore_sc.rng_mode && !evcore_sc.balloon_mode &&
			    !evcore_sc.net_mode &&
			    !evcore_sc.input_mode && !evcore_sc.gpu_mode &&
			    !evcore_sc.snd_mode && !evcore_sc.evio_mode) {
				mutex_enter(&evcore_sc.lock);
				evcore_sc.stopped = 1;
				cv_broadcast(&evcore_sc.cv);
				mutex_exit(&evcore_sc.lock);
				if (evcore_sc.lwp != NULL) {
					kthread_join(evcore_sc.lwp);
					evcore_sc.lwp = NULL;
				}
				virtio_serial_shutdown();
			}
			evcore_balloon_detach(&evballoon_sc);
			if (evcore_sc.balloon_mode) {
				evcore_balloon_detach(&evcore_sc);
			}
			if (evcore_sc.rng_mode) {
				rnd_detach_source(&evcore_sc.rnd_source);
				virtio_rng_shutdown_inst(0);
			}
			if (evrng_sc.rng_mode) {
				rnd_detach_source(&evrng_sc.rnd_source);
				virtio_rng_shutdown_inst(0);
				evrng_sc.rng_mode = 0;
			}
			if (evgpu_sc.gpu_mode) {
				evgpu_sc.gpu_mode = 0;
				evgpu_sc.attached = 0;
			}
			evcore_sc.attached = 0;
			evcore_sc.blk_mode = 0;
			evcore_sc.rng_mode = 0;
			evcore_sc.balloon_mode = 0;
			evcore_sc.net_mode = 0;
		}
		mutex_destroy(&evcore_dma_lock);
		evio_blk_devsw_fini();
		evio_net_if_fini();
		evcore_snd_fini_pseudo();
		found = 0;
		return (0);
	default:
		return (ENOTTY);
	}
}

MODULE(MODULE_CLASS_MISC, evcore, NULL);
