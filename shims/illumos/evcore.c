/*
 * illumos kernel shim for the portable Rust virtio core (virtio-core, no_std staticlib).
 *
 * A loadable illumos driver (`evcore`) that implements the C `HalTable` using illumos DDI:
 *   - PCI config space via pci_config_setup() and pci_config_get/put accessors
 *   - BAR mapping via ddi_regs_map_setup() on the device reg properties
 *   - DMA buffers via ddi_dma_alloc_handle() + ddi_dma_mem_alloc() + ddi_dma_addr_bind_handle()
 *   - time via gethrtime() and drv_usecwait()
 * and drives a virtio-serial PCI function (QEMU virtio-serial-pci-non-transitional,
 * 1af4:1043) with the Rust core, serving the private EVRP RPC protocol over the named port
 * using kernel VFS calls (vn_openat/vn_rdwr/VN_RELE/fop_getattr/fop_readdir).
 *
 * Build: see Makefile. Load with add_drv -i '"pci1af4,1043"' evcore or devfsadm -i evcore.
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
#include <sys/reboot.h>
#include <sys/uadmin.h>
#include <sys/proc.h>
#include <sys/klwp.h>
#include <sys/user.h>
#include <sys/signal.h>
#include <sys/siginfo.h>
#include <sys/wait.h>
#include <sys/procset.h>
#include <sys/exec.h>
#include <sys/fcntl.h>
#include <sys/vmparam.h>
#include <vm/hat.h>
#include <vm/as.h>
#include <sys/model.h>
#include <sys/class.h>
#include <sys/vfs_opreg.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/buf.h>
#include <sys/open.h>
#include <sys/stat.h>
#include <sys/dkio.h>
#include <sys/disp.h>
#include <sys/audio/audio_driver.h>
#include <sys/mkdev.h>

#include "evcore_abi.h"

/* ABI structs and externs come from evcore_abi.h. */

/* ---- per-instance state (normally one device; use an array) ---- */

#define EVCORE_MAX 16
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
	int poll_exited;
	int blk_mode;
	int input_mode;
	int gpu_mode;
	int snd_mode;
	audio_dev_t *snd_adev;
	audio_engine_t *snd_engine;
	int evio_mode;
	int rpc_evio;
	int rng_mode;
	int balloon_mode;
	int port;
	/* Native virtio-balloon */
#define EVBALLOON_MAX_PAGES 8192
	void *balloon_va[EVBALLOON_MAX_PAGES];
	int balloon_npages;
	volatile int balloon_stop;
	ddi_taskq_t *tq;
	kmutex_t lock;
	kcondvar_t cv;
	struct HalTable hal;

	/* Real virtio-blk block device (cb_ops + minor nodes) */
	int blk_inst;
	int blk_unit;
	kmutex_t blk_mtx;
	dev_t blk_dev;
};

static struct evcore_state evcore_states[EVCORE_MAX];

/* Real block device entry points. */
static int evio_blk_open(dev_t *, int, int, struct cred *);
static int evio_blk_close(dev_t, int, int, struct cred *);
static int evio_blk_strategy(struct buf *);
static int evio_blk_read(dev_t, struct uio *, cred_t *);
static int evio_blk_write(dev_t, struct uio *, cred_t *);
static int evio_blk_ioctl(dev_t, int, intptr_t, int, struct cred *, int *);
static int evio_blk_attach(struct evcore_state *st, struct BarMap *bars);
static void evio_blk_detach(struct evcore_state *st);
static int evcore_ndev;
/* Serialises attach()/detach(): devfsadm and add_drv can probe/attach concurrently. */
static kmutex_t evcore_attach_lock;

static int
evcore_prop_int(dev_info_t *dip, const char *name, int def)
{
	int *vals = NULL;
	uint_t n = 0;
	int v = def;

	if (ddi_prop_lookup_int_array(DDI_DEV_T_ANY, dip, DDI_PROP_DONTPASS,
	    name, &vals, &n) == DDI_PROP_SUCCESS) {
		if (n > 0)
			v = vals[0];
		ddi_prop_free(vals);
	}
	return (v);
}

static struct evcore_state *
ev_from_hal(void *ctx)
{
	return (ctx);
}

/* ---- HAL implementation ---- */

/* MMIO accessors come from evcore_abi.h. */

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
 * Raw DMA allocator.
 *
 * The shared Rust dma_pool (crates/virtio-core/src/dma_pool.rs) asks this callback only for
 * whole contiguous chunks (64 KiB) and returns them on reset.  Every chunk is carved out of
 * one pre-mapped contiguous region (bump allocator); individual buffers inside a chunk are
 * managed and recycled by the Rust pool, not here.
 */
#define EVCORE_DMA_SIZE (4 * 1024 * 1024)
static kmutex_t evcore_dma_lock;
static struct EvDmaBump evcore_dma_bump;

static int
h_dma_alloc(void *ctx, size_t len, size_t align, struct DmaBuf *out)
{
	int ok;

	(void)ctx;
	mutex_enter(&evcore_dma_lock);
	ok = ev_dma_bump_alloc(&evcore_dma_bump, len, align, out);
	mutex_exit(&evcore_dma_lock);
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
	struct evcore_state *st = ev_from_hal(ctx);
	if (st->dma_h != NULL && b->virt >= evcore_dma_bump.base &&
	    b->virt < evcore_dma_bump.base + evcore_dma_bump.limit)
		(void) ddi_dma_sync(st->dma_h, (off_t)(b->virt - evcore_dma_bump.base),
		    b->len, DDI_DMA_SYNC_FORDEV);
}

static void
h_dma_sync_for_cpu(void *ctx, const struct DmaBuf *b)
{
	struct evcore_state *st = ev_from_hal(ctx);
	if (st->dma_h != NULL && b->virt >= evcore_dma_bump.base &&
	    b->virt < evcore_dma_bump.base + evcore_dma_bump.limit)
		(void) ddi_dma_sync(st->dma_h, (off_t)(b->virt - evcore_dma_bump.base),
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

/*
 * Resolve a path to a vnode. Directories are opened with VDIROPEN so that filesystems allow
 * them to be held; files are opened read/write with the usual illumos file flags.
 */
static int
ev_lookup(const char *p, int flags, vnode_t **vpp)
{
	int error;
	vnode_t *vp = NULL;

	error = vn_openat((char *)p, UIO_SYSSPACE, flags, 0644, &vp,
	    flags & FCREAT ? CRCREAT : 0, 0, NULL, -1);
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
	if ((error = lookupname(p, UIO_SYSSPACE, FOLLOW, NULL, &vp)) != 0)
		return (-error);
	bzero(&va, sizeof (va));
	va.va_mask = AT_SIZE | AT_MODE | AT_TYPE;
	error = fop_getattr(vp, &va, 0, kcred, NULL);
	VN_RELE(vp);
	if (error != 0)
		return (-error);
	*size = (uint64_t)va.va_size;
	*mode = (uint32_t)va.va_mode | (va.va_type == VDIR ? S_IFDIR : (va.va_type == VLNK ? S_IFLNK : S_IFREG));
	*mtime = 0;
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
	if (vp->v_type != VDIR) {
		VN_RELE(vp);
		return (-ENOTDIR);
	}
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
	/* ufs_readdir asserts the vnode is read-locked (RW_READ_HELD(&ip->i_rwlock)). */
	{
		int lock = VOP_RWLOCK(vp, V_WRITELOCK_FALSE, NULL);

		error = fop_readdir(vp, &uio, kcred, &eof, NULL, 0);
		if (lock != -1)
			VOP_RWUNLOCK(vp, lock, NULL);
	}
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



/* ---- delete_file (VFS remove/rmdir, recursive optional) ---- */

static int32_t
ev_delete_rec(const char *p, int recursive)
{
	char *list;
	char sub[1024];
	size_t plen;
	int error, i;
	uint32_t count, pos;

	if (!recursive) {
		error = vn_remove((char *)p, UIO_SYSSPACE, RMFILE);
		if (error != 0)
			error = vn_remove((char *)p, UIO_SYSSPACE, RMDIRECTORY);
		return (error == 0 ? 0 : -error);
	}
	list = kmem_alloc(4096, KM_SLEEP);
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
			    plen + 1 + nl + 1 > sizeof (sub))
				break;
			memcpy(sub, p, plen);
			sub[plen] = '/';
			memcpy(sub + plen + 1, list + pos, nl);
			sub[plen + 1 + nl] = 0;
			pos += nl;
			(void) ev_delete_rec(sub, 1);
		}
	}
	kmem_free(list, 4096);
	error = vn_remove((char *)p, UIO_SYSSPACE, RMDIRECTORY);
	return (error == 0 ? 0 : -error);
}

static int32_t
ops_delete_file(void *ctx, const uint8_t *path, size_t plen, uint8_t recursive)
{
	char p[512];

	(void)ctx;
	if (ev_path(path, plen, p, sizeof (p)) != 0)
		return (-EINVAL);
	return (ev_delete_rec(p, recursive != 0));
}

/* ---- process execution primitives (the job table lives in the Rust core) ----
 *
 * The RPC server runs in a real kernel process created with newproc() so that it has an LWP
 * (lwp_errno, waitid) and a file-descriptor table.  Exec is done with the kernel's native
 * spawn machinery (cfork with a kspawn_param_t): the child inherits our fd table subset,
 * applies file actions (stdout/stderr <- in-kernel capture sinks, cwd) and calls
 * exec_common() with UIO_SYSSPACE before entering userland via lwp_rtt_initial().
 */

#define EVPROC_MAX 16
#define EVSINK_CAP 65536

/* Kernel spawn structures (layouts verified against the r151060 genunix CTF). */
struct ev_spawn_param {
	uint32_t sp_size;
	uint32_t sp_datalen;
	uint32_t sp_attr_off;
	uint32_t sp_attr_len;
	uint32_t sp_fattr_off;
	uint32_t sp_fattr_cnt;
	uint32_t sp_shell_off;
	uint32_t sp_shell_len;
	uint32_t sp_path_off;
	uint32_t sp_path_len;
	uint32_t sp_sched_off;
	uint32_t sp_sched_len;
	uint8_t sp_data[];
};

struct ev_spawn_args {
	uint32_t sa_size;
	uint32_t sa_datalen;
	uint32_t sa_arg_off;
	uint32_t sa_arg_cnt;
	uint32_t sa_env_off;
	uint32_t sa_env_cnt;
	uint8_t sa_data[];
};

struct ev_kfile_attr {
	uint32_t kfa_len;
	uint32_t kfa_type;
	uint32_t kfa_pathsize;
	uint32_t kfa_oflag;
	uint32_t kfa_mode;
	int32_t kfa_filedes;
	int32_t kfa_newfiledes;
	char kfa_path[];
};

#define EV_FA_OPEN 0
#define EV_FA_CLOSE 1
#define EV_FA_DUP2 2
#define EV_FA_CHDIR 4

struct ev_kspawn {
	uint8_t ksp_complete;
	int32_t ksp_error;
	kmutex_t ksp_lock;
	kcondvar_t ksp_cv;
	char ksp_path[MAXPATHLEN];
	uint8_t ksp_audit;
	uint8_t pad1[5];
	vattr_t ksp_vattr;
	uint8_t ksp_have_vattr;
	uint8_t pad2[7];
	char *ksp_argv;
	uint32_t ksp_argc;
	uint32_t pad3;
	size_t ksp_argvsz;
	void *ksp_param;
	void *ksp_args;
	uint32_t ksp_parent_model;
	int32_t ksp_closefrom;
	int32_t *ksp_reffds;
	uint32_t ksp_nreffds;
	uint32_t pad4;
};

extern int64_t cfork(int, int, struct ev_kspawn *, int);
extern int waitid(idtype_t, id_t, k_siginfo_t *, int);
extern int fdup2(int, int);

_Static_assert(offsetof(struct ev_spawn_param, sp_data) == 48, "spawn_param layout");
_Static_assert(offsetof(struct ev_spawn_args, sa_data) == 24, "spawn_args layout");
_Static_assert(sizeof (struct ev_kfile_attr) == 28, "kfile_attr layout");
_Static_assert(offsetof(struct ev_kspawn, ksp_lock) == 8, "kspawn lock");
_Static_assert(offsetof(struct ev_kspawn, ksp_cv) == 16, "kspawn cv");
_Static_assert(offsetof(struct ev_kspawn, ksp_path) == 18, "kspawn path");
_Static_assert(offsetof(struct ev_kspawn, ksp_vattr) == 1048, "kspawn vattr");
_Static_assert(offsetof(struct ev_kspawn, ksp_param) == 1216, "kspawn param");
_Static_assert(offsetof(struct ev_kspawn, ksp_args) == 1224, "kspawn args");
_Static_assert(offsetof(struct ev_kspawn, ksp_parent_model) == 1232, "kspawn model");
_Static_assert(offsetof(struct ev_kspawn, ksp_closefrom) == 1236, "kspawn closefrom");
_Static_assert(offsetof(struct ev_kspawn, ksp_nreffds) == 1248, "kspawn nreffds");
_Static_assert(sizeof (struct ev_kspawn) == 1256, "kspawn size");

struct evsink {
	kmutex_t lock;
	char *buf;
	size_t len;
	int eof;
};

static vnodeops_t *evsink_ops;

static int
evsink_vop_write(vnode_t *vp, uio_t *uio, int ioflag, cred_t *cr,
    caller_context_t *ct)
{
	struct evsink *sk = vp->v_data;
	char tmp[512];

	(void)ioflag;
	(void)cr;
	(void)ct;
	while (uio->uio_resid > 0) {
		size_t n = (size_t)uio->uio_resid;

		if (n > sizeof (tmp))
			n = sizeof (tmp);
		if (uiomove(tmp, n, UIO_WRITE, uio) != 0)
			return (EFAULT);
		mutex_enter(&sk->lock);
		if (sk->len < EVSINK_CAP) {
			size_t room = EVSINK_CAP - sk->len;

			if (n > room)
				n = room;
			memcpy(sk->buf + sk->len, tmp, n);
			sk->len += n;
		}
		mutex_exit(&sk->lock);
	}
	return (0);
}

static int
evsink_vop_close(vnode_t *vp, int flag, int count, offset_t offset, cred_t *cr,
    caller_context_t *ct)
{
	(void)vp;
	(void)flag;
	(void)count;
	(void)offset;
	(void)cr;
	(void)ct;
	return (0);
}

static void
evsink_vop_inactive(vnode_t *vp, cred_t *cr, caller_context_t *ct)
{
	(void)cr;
	(void)ct;
	mutex_enter(&vp->v_lock);
	VN_RELE_LOCKED(vp);
	if (vp->v_count != 0) {
		mutex_exit(&vp->v_lock);
		return;
	}
	mutex_exit(&vp->v_lock);
	vn_invalid(vp);
	vn_free(vp);
}

static int
evsink_vop_getattr(vnode_t *vp, vattr_t *vap, int flags, cred_t *cr,
    caller_context_t *ct)
{
	(void)vp;
	(void)flags;
	(void)cr;
	(void)ct;
	bzero(vap, sizeof (*vap));
	vap->va_mask = AT_ALL;
	vap->va_type = VFIFO;
	vap->va_mode = S_IFIFO | 0666;
	vap->va_nlink = 1;
	vap->va_size = 0;
	vap->va_uid = 0;
	vap->va_gid = 0;
	return (0);
}

static const fs_operation_def_t evsink_vnodeops_templ[] = {
	VOPNAME_WRITE,		{ .vop_write = evsink_vop_write },
	VOPNAME_CLOSE,		{ .vop_close = evsink_vop_close },
	VOPNAME_GETATTR,	{ .vop_getattr = evsink_vop_getattr },
	VOPNAME_INACTIVE,	{ .vop_inactive = evsink_vop_inactive },
	NULL,			NULL
};

static struct evsink *
evsink_alloc(void)
{
	struct evsink *sk;

	sk = kmem_zalloc(sizeof (*sk), KM_SLEEP);
	sk->buf = kmem_alloc(EVSINK_CAP, KM_SLEEP);
	mutex_init(&sk->lock, NULL, MUTEX_DEFAULT, NULL);
	return (sk);
}

static void
evsink_free(struct evsink *sk)
{
	if (sk == NULL)
		return;
	mutex_destroy(&sk->lock);
	kmem_free(sk->buf, EVSINK_CAP);
	kmem_free(sk, sizeof (*sk));
}

static size_t
evsink_drain(struct evsink *sk, uint8_t *out, size_t cap, int *eof)
{
	size_t n;

	if (sk == NULL) {
		*eof = 1;
		return (0);
	}
	mutex_enter(&sk->lock);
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
	mutex_exit(&sk->lock);
	return (n);
}

static int
evsink_install(struct evsink *sk, int *fdp)
{
	vnode_t *vp;
	file_t *fp;
	int fd, error;

	if (evsink_ops == NULL) {
		error = vn_make_ops("evsink", evsink_vnodeops_templ,
		    &evsink_ops);
		if (error != 0)
			return (error);
	}
	vp = vn_alloc(KM_SLEEP);
	if (vp == NULL)
		return (ENOMEM);
	vn_setops(vp, evsink_ops);
	vp->v_type = VFIFO;
	vp->v_vfsp = rootdir->v_vfsp;
	vp->v_data = sk;
	error = falloc(vp, FWRITE, &fp, &fd);
	if (error != 0) {
		VN_RELE(vp);
		return (error);
	}
	mutex_exit(&fp->f_tlock);
	setf(fd, fp);
	*fdp = fd;
	return (0);
}

static void
ev_fd_close(int fd)
{
	if (fd >= 0)
		(void) closeandsetf(fd, NULL);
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

/* Append a file action record to a spawn_param data buffer. */
static size_t
ev_fa_put(uint8_t *data, size_t off, uint32_t type, const char *path,
    int32_t filedes, int32_t newfiledes)
{
	struct ev_kfile_attr *kfa = (struct ev_kfile_attr *)(data + off);
	uint32_t plen = path != NULL ? (uint32_t)strlen(path) + 1 : 0;
	uint32_t len = (28 + plen + 3) & ~3U;

	memset(kfa, 0, 28 + plen);
	kfa->kfa_len = len;
	kfa->kfa_type = type;
	kfa->kfa_pathsize = plen;
	kfa->kfa_oflag = (type == EV_FA_OPEN) ? O_RDONLY : 0;
	kfa->kfa_mode = 0;
	kfa->kfa_filedes = filedes;
	kfa->kfa_newfiledes = newfiledes;
	if (path != NULL)
		memcpy(kfa->kfa_path, path, plen);
	return (off + len);
}

static int32_t
ops_proc_spawn(void *ctx, const uint8_t *shell, size_t shell_len,
    const struct EvrpStr *argv, size_t argc, const uint8_t *cwd, size_t cwd_len,
    const struct EvrpStr *env, size_t envc, uint32_t timeout_sec, uint64_t *out_pid)
{
	struct evspawn_ctx {
		char *strs[40];
		int nstr;
	} c;
	struct evsink *out = NULL, *err = NULL;
	int outfd = -1, errfd = -1;
	int i, error, slot = -1, pid = 0;
	int nargs, nenv;
	char *cwd_s = NULL;
	size_t total_args = 0, total_env = 0;
	uint8_t *args_blob = NULL, *param_blob = NULL;
	struct ev_spawn_args *sa;
	struct ev_spawn_param *sp;
	struct ev_kspawn *ksp = NULL;
	int64_t ret;
	klwp_t *lwp;
	int fa_cnt;
	size_t off;

	(void)ctx;
	(void)timeout_sec;
	if (argc > 16 || envc > 16)
		return (-E2BIG);
	for (i = 0; i < EVPROC_MAX; i++)
		if (!evprocs[i].used) { slot = i; break; }
	if (slot < 0)
		return (-ENOMEM);

	memset(&c, 0, sizeof (c));
	/* Build argv: shell mode -> {"/bin/sh","-c",shell}, else caller's argv. */
	if (shell_len > 0) {
		c.strs[0] = "/bin/sh";
		c.strs[1] = "-c";
		c.strs[2] = kmem_alloc(shell_len + 1, KM_SLEEP);
		memcpy(c.strs[2], shell, shell_len);
		c.strs[2][shell_len] = 0;
		c.nstr = 3;
	} else {
		if (argc == 0)
			return (-EINVAL);
		for (i = 0; i < (int)argc; i++) {
			c.strs[i] = kmem_alloc(argv[i].len + 1, KM_SLEEP);
			memcpy(c.strs[i], argv[i].p, argv[i].len);
			c.strs[i][argv[i].len] = 0;
		}
		c.nstr = (int)argc;
	}
	nargs = c.nstr;
	for (i = 0; i < nargs; i++)
		total_args += strlen(c.strs[i]) + 1;
	/* env strings live after argv strings in c.strs[16..] */
	{
		char *envs[17];
		nenv = (int)envc;
		for (i = 0; i < nenv; i++) {
			envs[i] = kmem_alloc(env[i].len + 1, KM_SLEEP);
			memcpy(envs[i], env[i].p, env[i].len);
			envs[i][env[i].len] = 0;
			total_env += env[i].len + 1;
		}
		if (cwd_len > 0) {
			cwd_s = kmem_alloc(cwd_len + 1, KM_SLEEP);
			memcpy(cwd_s, cwd, cwd_len);
			cwd_s[cwd_len] = 0;
		}

		args_blob = kmem_alloc(24 + total_args + total_env, KM_SLEEP);
		sa = (struct ev_spawn_args *)args_blob;
		memset(sa, 0, 24);
		sa->sa_arg_off = 0;
		sa->sa_arg_cnt = (uint32_t)nargs;
		sa->sa_env_off = (uint32_t)total_args;
		sa->sa_env_cnt = (uint32_t)nenv;
		off = 0;
		for (i = 0; i < nargs; i++) {
			size_t l = strlen(c.strs[i]) + 1;
			memcpy(sa->sa_data + off, c.strs[i], l);
			off += l;
		}
		for (i = 0; i < nenv; i++) {
			size_t l = strlen(envs[i]) + 1;
			memcpy(sa->sa_data + off, envs[i], l);
			off += l;
		}
		sa->sa_datalen = (uint32_t)off;
		sa->sa_size = (uint32_t)(24 + off);
		for (i = 0; i < nenv; i++)
			kmem_free(envs[i], env[i].len + 1);

		/* File actions: /dev/null->0, out->1, err->2, close out/err, optional chdir. */
		out = evsink_alloc();
		err = evsink_alloc();
		if ((error = evsink_install(out, &outfd)) != 0 ||
		    (error = evsink_install(err, &errfd)) != 0) {
			ev_fd_close(outfd);
			evsink_free(out);
			evsink_free(err);
			error = error != 0 ? error : ENOMEM;
			goto out_fail;
		}
		/*
		 * Move the sinks out of the low fd range so the child's file actions
		 * (open /dev/null on fd 0, dup2 to 1/2) do not collide with them.
		 */
		if (outfd != 10) {
			if ((error = fdup2(outfd, 10)) != 0) {
				cmn_err(CE_WARN, "evcore: fdup2 out %d->10 failed %d", outfd, error);
				goto sink_fail;
			}
			ev_fd_close(outfd);
			outfd = 10;
		}
		if (errfd != 11) {
			if ((error = fdup2(errfd, 11)) != 0) {
				cmn_err(CE_WARN, "evcore: fdup2 err %d->11 failed %d", errfd, error);
				goto sink_fail;
			}
			ev_fd_close(errfd);
			errfd = 11;
		}
		goto sinks_ok;
sink_fail:
		ev_fd_close(outfd);
		ev_fd_close(errfd);
		evsink_free(out);
		evsink_free(err);
		goto out_fail;
sinks_ok:
		fa_cnt = 4 + (cwd_s != NULL ? 1 : 0);
		param_blob = kmem_zalloc(48 + 2048, KM_SLEEP);
		sp = (struct ev_spawn_param *)param_blob;
		off = 0;
		/*
		 * stdout/stderr already point at our sinks (moved to fds 10/11 above);
		 * have the child dup them to 1/2 and drop the originals so the exec'd
		 * program does not inherit sink fds 10/11.  The child-side FA_OPEN
		 * (kopen()) action is intentionally not used: it proved unstable in this
		 * kernel path; stdin stays inherited.
		 */
		off = ev_fa_put(sp->sp_data, off, EV_FA_DUP2, NULL, outfd, 1);
		off = ev_fa_put(sp->sp_data, off, EV_FA_DUP2, NULL, errfd, 2);
		off = ev_fa_put(sp->sp_data, off, EV_FA_CLOSE, NULL, outfd, 0);
		off = ev_fa_put(sp->sp_data, off, EV_FA_CLOSE, NULL, errfd, 0);
		if (cwd_s != NULL)
			off = ev_fa_put(sp->sp_data, off, EV_FA_CHDIR, cwd_s, 0, 0);
		sp->sp_fattr_off = 0;
		sp->sp_fattr_cnt = (uint32_t)fa_cnt;
		sp->sp_datalen = (uint32_t)off;
		sp->sp_size = (uint32_t)(48 + off);

		ksp = kmem_zalloc(sizeof (*ksp), KM_SLEEP);
		mutex_init(&ksp->ksp_lock, NULL, MUTEX_DEFAULT, NULL);
		cv_init(&ksp->ksp_cv, NULL, CV_DEFAULT, NULL);
		strlcpy(ksp->ksp_path, c.strs[0], sizeof (ksp->ksp_path));
		ksp->ksp_param = sp;
		ksp->ksp_args = sa;
		ksp->ksp_parent_model = DATAMODEL_NATIVE;
		ksp->ksp_closefrom = INT_MAX;
		{
			int reffds[2];
			reffds[0] = outfd;
			reffds[1] = errfd;
			ksp->ksp_reffds = reffds;
			ksp->ksp_nreffds = 2;
			mutex_enter(&ksp->ksp_lock);
			lwp = ttolwp(curthread);
			if (lwp != NULL)
				lwp->lwp_errno = 0;
			ret = cfork(0, 0, ksp, 0);
			lwp = ttolwp(curthread);
			if (lwp != NULL && lwp->lwp_errno == 0) {
				while (!ksp->ksp_complete)
					cv_wait(&ksp->ksp_cv, &ksp->ksp_lock);
				error = ksp->ksp_error;
				pid = (int)(uint32_t)ret;
			} else {
				error = lwp != NULL ? lwp->lwp_errno : EAGAIN;
			}
		}
		mutex_exit(&ksp->ksp_lock);
		mutex_destroy(&ksp->ksp_lock);
		cv_destroy(&ksp->ksp_cv);
		kmem_free(ksp, sizeof (*ksp));
		kmem_free(param_blob, 48 + 2048);
		kmem_free(args_blob, 24 + total_args + total_env);
		ev_fd_close(outfd);
		ev_fd_close(errfd);
		if (error != 0 || pid <= 0) {
			evsink_free(out);
			evsink_free(err);
			error = error != 0 ? error : EAGAIN;
			goto out_fail;
		}
		evprocs[slot].used = 1;
		evprocs[slot].pid = pid;
		evprocs[slot].out = out;
		evprocs[slot].err = err;
		evprocs[slot].reaped = 0;
		evprocs[slot].code = 0;
		evprocs[slot].sig = 0;
		*out_pid = (uint64_t)pid;
		for (i = 0; i < nargs; i++)
			if (!(shell_len > 0 && i < 2))
				kmem_free(c.strs[i], strlen(c.strs[i]) + 1);
		if (cwd_s != NULL)
			kmem_free(cwd_s, cwd_len + 1);
		return (0);
	}
out_fail:
	for (i = 0; i < nargs; i++)
		if (!(shell_len > 0 && i < 2))
			kmem_free(c.strs[i], strlen(c.strs[i]) + 1);
	if (cwd_s != NULL)
		kmem_free(cwd_s, cwd_len + 1);
	if (args_blob != NULL)
		kmem_free(args_blob, 24 + total_args + total_env);
	return (-error);
}

static int32_t
ops_proc_poll(void *ctx, uint64_t pid, uint8_t *out, size_t outcap, size_t *outlen,
    uint8_t *err, size_t errcap, size_t *errlen, uint8_t *exited,
    int32_t *code, int32_t *sig)
{
	struct evproc *pr;
	k_siginfo_t info;
	int error, oeof, eeof;

	(void)ctx;
	pr = evproc_find((int)pid);
	if (pr == NULL)
		return (-ESRCH);
	*outlen = evsink_drain(pr->out, out, outcap, &oeof);
	*errlen = evsink_drain(pr->err, err, errcap, &eeof);

	if (!pr->reaped) {
		bzero(&info, sizeof (info));
		error = waitid(P_PID, (id_t)pid, &info, WEXITED | WNOHANG);
		if (error == 0 && info.si_pid == (pid_t)pid) {
			pr->reaped = 1;
			if (info.si_code == CLD_EXITED) {
				pr->code = info.si_status;
				pr->sig = 0;
			} else {
				pr->code = -1;
				pr->sig = info.si_status;
			}
		} else if (error == ECHILD) {
			pr->reaped = 1;
			pr->code = -1;
			pr->sig = 0;
		}
		if (pr->reaped) {
			if (pr->out != NULL) {
				mutex_enter(&pr->out->lock);
				pr->out->eof = 1;
				mutex_exit(&pr->out->lock);
			}
			if (pr->err != NULL) {
				mutex_enter(&pr->err->lock);
				pr->err->eof = 1;
				mutex_exit(&pr->err->lock);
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
	(void)ctx;
	(void)kill((pid_t)pid, SIGKILL);
	return (0);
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

/* ---- real virtio-blk block device (cb_ops, major/minor nodes) ---- */

#define EVIO_BLK_MINOR_BASE 0x2000

static int evio_blk_next_unit;
static struct evcore_state *evio_blk_by_unit[EVCORE_MAX];

static struct evcore_state *
evio_blk_sc(dev_t dev)
{
	int u = getminor(dev) - EVIO_BLK_MINOR_BASE;

	if (u >= 0 && u < EVCORE_MAX)
		return (evio_blk_by_unit[u]);
	return (NULL);
}

static int
evio_blk_open(dev_t *devp, int flag, int otyp, struct cred *credp)
{
	struct evcore_state *st = evio_blk_sc(*devp);

	if (st == NULL || st->blk_inst < 0)
		return (ENXIO);
	return (0);
}

static int
evio_blk_close(dev_t dev, int flag, int otyp, struct cred *credp)
{
	(void)dev; (void)flag; (void)otyp; (void)credp;
	return (0);
}

static void
evio_blk_minphys(struct buf *bp)
{
	if (bp->b_bcount > maxphys)
		bp->b_bcount = maxphys;
}

static int
evio_blk_strategy(struct buf *bp)
{
	struct evcore_state *st = evio_blk_sc(bp->b_edev);
	offset_t off;
	uint64_t cap;
	size_t nbytes;
	int rc;

	if (st == NULL || st->blk_inst < 0) {
		bp->b_error = ENXIO;
		bp->b_flags |= B_ERROR;
		goto done;
	}
	cap = virtio_blk_capacity_inst(st->blk_inst) * 512ULL;
	off = (offset_t)bp->b_blkno * DEV_BSIZE;
	if (off < 0 || (uint64_t)off >= cap) {
		bp->b_error = EINVAL;
		bp->b_flags |= B_ERROR;
		goto done;
	}
	nbytes = MIN((size_t)bp->b_bcount, (size_t)(cap - (uint64_t)off));
	bp_mapin(bp);
	mutex_enter(&st->blk_mtx);
	if (bp->b_flags & B_READ)
		rc = virtio_blk_read_inst(st->blk_inst, (uint64_t)off / 512,
		    (uint8_t *)bp->b_un.b_addr, nbytes);
	else
		rc = virtio_blk_write_inst(st->blk_inst, (uint64_t)off / 512,
		    (const uint8_t *)bp->b_un.b_addr, nbytes);
	mutex_exit(&st->blk_mtx);
	if (rc != (int)nbytes) {
		bp->b_error = EIO;
		bp->b_flags |= B_ERROR;
		bp->b_resid = bp->b_bcount;
	} else {
		bp->b_resid = bp->b_bcount - nbytes;
	}
done:
	biodone(bp);
	return (0);
}

static int
evio_blk_read(dev_t dev, struct uio *uiop, cred_t *credp)
{
	(void)credp;
	return (physio(evio_blk_strategy, NULL, dev, B_READ, evio_blk_minphys, uiop));
}

static int
evio_blk_write(dev_t dev, struct uio *uiop, cred_t *credp)
{
	(void)credp;
	return (physio(evio_blk_strategy, NULL, dev, B_WRITE, evio_blk_minphys, uiop));
}

static int
evio_blk_ioctl(dev_t dev, int cmd, intptr_t arg, int mode, cred_t *credp, int *rvalp)
{
	struct evcore_state *st = evio_blk_sc(dev);
	uint64_t cap;

	(void)credp; (void)rvalp;
	if (st == NULL || st->blk_inst < 0)
		return (ENXIO);
	cap = virtio_blk_capacity_inst(st->blk_inst);
	switch (cmd) {
	case DKIOCINFO: {
		struct dk_cinfo ci;
		bzero(&ci, sizeof (ci));
		ci.dki_ctype = DKC_SCSI_CCS;
		ci.dki_cnum = ddi_driver_major(st->dip);
		ci.dki_addr = 0;
		ci.dki_space = 0;
		ci.dki_prio = 0;
		ci.dki_vec = 0;
		ci.dki_unit = (uint_t)st->blk_unit;
		ci.dki_slave = st->blk_unit;
		ci.dki_partition = 0;
		ci.dki_maxtransfer = maxphys / DEV_BSIZE;
		if (ddi_copyout(&ci, (void *)arg, sizeof (ci), mode) != 0)
			return (EFAULT);
		return (0);
	}
	case DKIOCGMEDIAINFO: {
		struct dk_minfo mi;
		bzero(&mi, sizeof (mi));
		mi.dki_media_type = DK_FIXED_DISK;
		mi.dki_lbsize = 512;
		mi.dki_capacity = cap;
		if (ddi_copyout(&mi, (void *)arg, sizeof (mi), mode) != 0)
			return (EFAULT);
		return (0);
	}
	case DKIOCGGEOM: {
		struct dk_geom g;
		bzero(&g, sizeof (g));
		g.dkg_ncyl = (uint16_t)(cap / (63 * 16));
		g.dkg_nhead = 16;
		g.dkg_nsect = 63;
		g.dkg_intrlv = 0;
		g.dkg_rpm = 7200;
		g.dkg_pcyl = g.dkg_ncyl;
		if (ddi_copyout(&g, (void *)arg, sizeof (g), mode) != 0)
			return (EFAULT);
		return (0);
	}
	case DKIOCFLUSHWRITECACHE:
		mutex_enter(&st->blk_mtx);
		(void) virtio_blk_flush_inst(st->blk_inst);
		mutex_exit(&st->blk_mtx);
		return (0);
	default:
		return (ENOTTY);
	}
}

static struct cb_ops evio_blk_cb_ops = {
	.cb_open = evio_blk_open,
	.cb_close = evio_blk_close,
	.cb_strategy = evio_blk_strategy,
	.cb_print = nodev,
	.cb_dump = nodev,
	.cb_read = evio_blk_read,
	.cb_write = evio_blk_write,
	.cb_ioctl = evio_blk_ioctl,
	.cb_devmap = nodev,
	.cb_mmap = nodev,
	.cb_segmap = nodev,
	.cb_chpoll = nochpoll,
	.cb_prop_op = ddi_prop_op,
	.cb_str = NULL,
	.cb_flag = D_MP,
	.cb_rev = CB_REV,
	.cb_aread = nodev,
	.cb_awrite = nodev,
};

/*
 * Audio framework installs its own cb_ops (open/close/read/write/ioctl) and
 * getinfo via audio_init_ops().  evcore also owns the evio-blk block device,
 * so keep the audio ops pointer and dispatch by minor number.
 */
static struct cb_ops *ev_audio_cb_ops;
static int (*ev_audio_getinfo)(dev_info_t *, ddi_info_cmd_t, void *, void **);

static int
evcore_cb_open(dev_t *devp, int flag, int otyp, struct cred *credp)
{
	if (evio_blk_sc(*devp) != NULL)
		return (evio_blk_open(devp, flag, otyp, credp));
	if (ev_audio_cb_ops != NULL && ev_audio_cb_ops->cb_open != NULL)
		return (ev_audio_cb_ops->cb_open(devp, flag, otyp, credp));
	return (ENXIO);
}

static int
evcore_cb_close(dev_t dev, int flag, int otyp, struct cred *credp)
{
	if (evio_blk_sc(dev) != NULL)
		return (evio_blk_close(dev, flag, otyp, credp));
	if (ev_audio_cb_ops != NULL && ev_audio_cb_ops->cb_close != NULL)
		return (ev_audio_cb_ops->cb_close(dev, flag, otyp, credp));
	return (0);
}

static int
evcore_cb_read(dev_t dev, struct uio *uio, struct cred *credp)
{
	if (evio_blk_sc(dev) != NULL)
		return (evio_blk_read(dev, uio, credp));
	if (ev_audio_cb_ops != NULL && ev_audio_cb_ops->cb_read != NULL)
		return (ev_audio_cb_ops->cb_read(dev, uio, credp));
	return (ENXIO);
}

static int
evcore_cb_write(dev_t dev, struct uio *uio, struct cred *credp)
{
	if (evio_blk_sc(dev) != NULL)
		return (evio_blk_write(dev, uio, credp));
	if (ev_audio_cb_ops != NULL && ev_audio_cb_ops->cb_write != NULL)
		return (ev_audio_cb_ops->cb_write(dev, uio, credp));
	return (ENXIO);
}

static int
evcore_cb_ioctl(dev_t dev, int cmd, intptr_t arg, int mode, struct cred *credp,
    int *rvalp)
{
	if (evio_blk_sc(dev) != NULL)
		return (evio_blk_ioctl(dev, cmd, arg, mode, credp, rvalp));
	if (ev_audio_cb_ops != NULL && ev_audio_cb_ops->cb_ioctl != NULL)
		return (ev_audio_cb_ops->cb_ioctl(dev, cmd, arg, mode, credp,
		    rvalp));
	return (ENOTTY);
}

static int
evcore_cb_chpoll(dev_t dev, short events, int anyyet, short *reventsp,
    struct pollhead **phpp)
{
	if (evio_blk_sc(dev) != NULL)
		return (nochpoll(dev, events, anyyet, reventsp, phpp));
	if (ev_audio_cb_ops != NULL && ev_audio_cb_ops->cb_chpoll != NULL)
		return (ev_audio_cb_ops->cb_chpoll(dev, events, anyyet, reventsp,
		    phpp));
	return (ENXIO);
}

static struct cb_ops evcore_cb_ops = {
	.cb_open = evcore_cb_open,
	.cb_close = evcore_cb_close,
	.cb_strategy = evio_blk_strategy,
	.cb_print = nodev,
	.cb_dump = nodev,
	.cb_read = evcore_cb_read,
	.cb_write = evcore_cb_write,
	.cb_ioctl = evcore_cb_ioctl,
	.cb_devmap = nodev,
	.cb_mmap = nodev,
	.cb_segmap = nodev,
	.cb_chpoll = evcore_cb_chpoll,
	.cb_prop_op = ddi_prop_op,
	.cb_str = NULL,
	.cb_flag = D_MP | D_64BIT,
	.cb_rev = CB_REV,
	.cb_aread = nodev,
	.cb_awrite = nodev,
};

static int
evio_blk_attach(struct evcore_state *st, struct BarMap *bars)
{
	int inst, rc;
	char name[32];
	dev_t dev;
	uint64_t cap;

	inst = virtio_blk_alloc_inst();
	if (inst < 0)
		return (-1);
	st->blk_inst = inst;
	rc = virtio_blk_init_pci_inst(inst, &st->hal, bars);
	if (rc != 0) {
		dev_err(st->dip, CE_WARN, "virtio_blk_init_pci_inst failed rc=%d", rc);
		virtio_blk_free_inst(inst);
		st->blk_inst = -1;
		return (-1);
	}
	cap = virtio_blk_capacity_inst(inst);
	if (cap == 0) {
		virtio_blk_shutdown_inst(inst);
		st->blk_inst = -1;
		return (-1);
	}
	mutex_init(&st->blk_mtx, NULL, MUTEX_DRIVER, NULL);
	st->blk_unit = evio_blk_next_unit++;
	if (st->blk_unit < EVCORE_MAX)
		evio_blk_by_unit[st->blk_unit] = st;
	(void) snprintf(name, sizeof (name), "evio-blk%d", st->blk_unit);
	if (ddi_create_minor_node(st->dip, name, S_IFBLK,
	    EVIO_BLK_MINOR_BASE + st->blk_unit, DDI_NT_BLOCK, 0) != DDI_SUCCESS) {
		dev_err(st->dip, CE_WARN, "ddi_create_minor_node(%s) failed", name);
		return (-1);
	}
	dev = makedevice(ddi_driver_major(st->dip),
	    EVIO_BLK_MINOR_BASE + st->blk_unit);
	st->blk_dev = dev;
	dev_err(st->dip, CE_NOTE, "virtio-blk evio-blk%d cap=%llu bs=%u inst=%d",
	    st->blk_unit, (unsigned long long)cap,
	    virtio_blk_block_size_inst(inst), inst);
	return (0);
}

static void
evio_blk_detach(struct evcore_state *st)
{
	if (st->blk_inst >= 0) {
		virtio_blk_shutdown_inst(st->blk_inst);
		st->blk_inst = -1;
	}
}

/* ---- native virtio-balloon ---- */
extern struct as kas;
extern int newproc(void (*)(), caddr_t, id_t, int, struct contract **, pid_t);

static void
evcore_balloon_loop(void *arg)
{
	struct evcore_state *st = arg;

	init_mstate(curthread, LMS_SYSTEM);
	for (;;) {
		uint32_t target;

		mutex_enter(&st->lock);
		if (st->balloon_stop) {
			mutex_exit(&st->lock);
			break;
		}
		mutex_exit(&st->lock);
		(void)virtio_balloon_config_actual();
		target = virtio_balloon_num_pages();
		while (virtio_balloon_actual() < target &&
		    st->balloon_npages < EVBALLOON_MAX_PAGES) {
			caddr_t va;
			pfn_t pfn;
			uint32_t pfnu;

			va = kmem_alloc(PAGESIZE, KM_SLEEP);
			if (va == NULL)
				break;
			pfn = hat_getpfnum(kas.a_hat, va);
			if (pfn == PFN_INVALID) {
				cmn_err(CE_WARN, "evcore: balloon hat_getpfnum invalid");
				kmem_free(va, PAGESIZE);
				break;
			}
			pfnu = (uint32_t)pfn;
			{
				int irc = virtio_balloon_inflate(&pfnu, 1);
				if (irc != 1) {
					cmn_err(CE_WARN, "evcore: balloon inflate pfn=%u rc=%d", pfnu, irc);
					kmem_free(va, PAGESIZE);
					break;
				}
			}
			st->balloon_va[st->balloon_npages++] = va;
		}
		while (virtio_balloon_actual() > target && st->balloon_npages > 0) {
			void *va = st->balloon_va[st->balloon_npages - 1];
			uint32_t pfnu = (uint32_t)hat_getpfnum(kas.a_hat, (caddr_t)va);

			{
				int drc = virtio_balloon_deflate(&pfnu, 1);
				if (drc != 1) {
					cmn_err(CE_WARN, "evcore: balloon deflate pfn=%u rc=%d", pfnu, drc);
					break;
				}
			}
			st->balloon_npages--;
			kmem_free(va, PAGESIZE);
		}
		/*
		 * Sleep (not delay(): delay() busy-waits for the whole interval and
		 * starved the guest).  cv_timedwait releases st->lock while waiting.
		 */
		mutex_enter(&st->lock);
		if (st->balloon_stop) {
			mutex_exit(&st->lock);
			break;
		}
		(void) cv_timedwait(&st->cv, &st->lock, drv_usectohz(100000));
		mutex_exit(&st->lock);
	}
	thread_exit();
}

/*
 * newproc(defaultcid) calls contract_ctor(), which dereferences ttolwp(curthread);
 * the ddi_attach() thread has no LWP.  Create the balloon process from a syscid
 * kernel process first (that path creates an LWP), which then spawns the
 * user-class process and keeps its process contract alive.
 */
static void
evcore_balloon_bootstrap(void *arg)
{
	int error;

	error = newproc((void (*)())evcore_balloon_loop, (caddr_t)arg,
	    defaultcid, minclsyspri, NULL, 0);
	if (error != 0) {
		cmn_err(CE_WARN, "evcore: newproc(balloon) failed %d", error);
		exit(CLD_EXITED, 1);
	}
	for (;;)
		delay(drv_usectohz(1000000));
}

/* ---- polling taskq ---- */

/*
 * Poll loop, run as the single taskq worker for this instance. The taskqueue has one worker
 * thread; the Rust core's state machine is only touched from this thread.
 */
static void
evcore_poll_loop(void *arg)
{
	struct evcore_state *st = arg;
	proc_t *p = curproc;

	/*
	 * The poll loop runs in a real kernel process (created with newproc() below) so that
	 * cfork()/waitid()/exec_common() have a proper LWP and file-descriptor table.
	 */
	p->p_usrstack = (caddr_t)USRSTACK;
	p->p_model = DATAMODEL_NATIVE;
	p->p_stk_ctl = 16ULL * 1024 * 1024;
	p->p_fno_ctl = 256;
	p->p_stkprot = PROT_ZFOD & ~PROT_EXEC;
	p->p_datprot = PROT_ZFOD & ~PROT_EXEC;
	/*
	 * newproc() inherits p0's SJCTL|SNOWAIT flags.  SNOWAIT means children
	 * never become zombies (they are auto-reaped), so waitid() would never
	 * report exit status for spawned jobs.  Clear it for this process.
	 */
	p->p_flag &= ~(SNOWAIT | SJCTL);
	/*
	 * newproc() copies the parent's (p0's) p_corefile/p_content, which are NULL
	 * before corectl_init(); cfork() unconditionally holds both, so give this
	 * process valid (empty) corectl state.
	 */
	{
		struct ev_corectl_path {
			refstr_t *ccp_path;
			kmutex_t ccp_mtx;
			uint32_t ccp_refcnt;
		} *cfp;
		struct ev_corectl_content {
			uint64_t ccc_content;
			kmutex_t ccc_mtx;
			uint32_t ccc_refcnt;
		} *ccp;

		cfp = kmem_zalloc(sizeof (*cfp), KM_SLEEP);
		cfp->ccp_path = refstr_alloc("");
		mutex_init(&cfp->ccp_mtx, NULL, MUTEX_DEFAULT, NULL);
		cfp->ccp_refcnt = 1;
		ccp = kmem_zalloc(sizeof (*ccp), KM_SLEEP);
		ccp->ccc_content = 0;
		mutex_init(&ccp->ccc_mtx, NULL, MUTEX_DEFAULT, NULL);
		ccp->ccc_refcnt = 1;
		p->p_corefile = (struct corectl_path *)cfp;
		p->p_content = (struct corectl_content *)ccp;
	}
	init_mstate(curthread, LMS_SYSTEM);

	for (;;) {
		mutex_enter(&st->lock);
		if (st->stopped) {
			st->poll_exited = 1;
			cv_broadcast(&st->cv);
			mutex_exit(&st->lock);
			break;
		}
		mutex_exit(&st->lock);
		if (st->rpc_evio) {
			(void) evio_channel_poll();
			(void) virtio_rpc_poll_evio();
		} else {
			virtio_serial_poll();
			(void) virtio_rpc_poll();
		}
		if (evcore_shutdown_mode >= 0) {
			delay(drv_usectohz(200000));
			if (evcore_shutdown_mode == 2)
				(void) kadmin(A_REBOOT, AD_BOOT, NULL, kcred);
			else if (evcore_shutdown_mode == 1)
				(void) kadmin(A_SHUTDOWN, AD_HALT, NULL, kcred);
			else
				(void) kadmin(A_SHUTDOWN, AD_POWEROFF, NULL, kcred);
		}
		delay(drv_usectohz(1000));
	}
	thread_exit();
}

extern int newproc(void (*)(), caddr_t, id_t, int, struct contract **, pid_t);

/*
 * newproc() with a user-class cid (needed so the poll process has a process contract,
 * without which cfork()'s contract_process_fork() cannot work) calls contract_ctor(),
 * which dereferences ttolwp(curthread).  The ddi_attach() thread has no LWP, so first
 * create a syscid kernel process (that path skips contract_process_fork and creates an
 * LWP via lwp_create()); its entry then creates the real user-class poll process.
 */
static void
evcore_poll_bootstrap(void *arg)
{
	int error;

	error = newproc((void (*)())evcore_poll_loop, (caddr_t)arg, defaultcid,
	    59, NULL, 0);
	if (error != 0) {
		cmn_err(CE_WARN, "evcore: newproc(poll) failed %d", error);
		exit(CLD_EXITED, 1);
	}
	/*
	 * Stay alive: the process contract created for the poll process by
	 * newproc() is owned by this process, and sys_process_tmpl is
	 * CT_PR_NOORPHAN -- exiting here would kill the poll process with
	 * SIGKILL as an orphan.
	 */
	for (;;)
		delay(drv_usectohz(1000000));
}

static int
evcore_start_poll(struct evcore_state *st)
{
	return (newproc((void (*)())evcore_poll_bootstrap, (caddr_t)st, syscid,
	    minclsyspri, NULL, 0));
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
			dev_err(dip, CE_WARN, "no reg property for BAR%d", i);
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
			dev_err(dip, CE_WARN, "ddi_regs_map_setup BAR%d failed", i);
			return (DDI_FAILURE);
		}
		st->bars[i].h = h;
		st->bars[i].va = va;
		dev_err(dip, CE_NOTE, "BAR%d rn=%u -> %p", i, rn, va);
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
		dev_err(dip, CE_WARN, "ddi_dma_alloc_handle failed");
		return (DDI_FAILURE);
	}
	r = ddi_dma_mem_alloc(st->dma_h, EVCORE_DMA_SIZE, &acc,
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
	mutex_enter(&evcore_dma_lock);
	evcore_dma_bump.base = (uint8_t *)st->dma_va;
	evcore_dma_bump.pa = (uint64_t)cookie.dmac_laddress;
	evcore_dma_bump.off = 0;
	evcore_dma_bump.limit = EVCORE_DMA_SIZE;
	mutex_exit(&evcore_dma_lock);
	return (DDI_SUCCESS);
}

/*
 * Unbind + free the contiguous DMA region allocated in ev_alloc_dma().  ddi_dma_free_handle()
 * asserts that the handle is not bound (!dma->dp_inuse), so an attached handle MUST be
 * unbound first or the kernel panics (rootnex_coredma_freehdl: assertion failed !dma->dp_inuse).
 */
static void
ev_free_dma(struct evcore_state *st)
{
	if (st->dma_h != NULL) {
		(void) ddi_dma_unbind_handle(st->dma_h);
		if (st->dma_va != NULL)
			ddi_dma_mem_free(&st->dma_acc);
		ddi_dma_free_handle(&st->dma_h);
		st->dma_h = NULL;
		st->dma_va = NULL;
	}
}

/* ---- native virtio-snd -> illumos audio framework (audio(7D)) ---- */

struct evsnd_ctx {
	struct evcore_state *st;
	int stream_id;
	kmutex_t lock;
	kcondvar_t cv;
	volatile int running;
	volatile int stop;
	volatile uint64_t count;
	caddr_t buf;
	uint_t nframes;
	uint_t fragfr;
};

static struct evsnd_ctx evsnd;

static int
evsnd_engine_open(void *arg, int flag, uint_t *nframes, caddr_t *bufp)
{
	(void)arg; (void)flag;
	if (evsnd.buf == NULL) {
		evsnd.buf = kmem_alloc(32768, KM_SLEEP);
		evsnd.nframes = 32768 / 4;
		evsnd.fragfr = 480;	/* 48000 Hz / 100 Hz */
	}
	bzero(evsnd.buf, evsnd.nframes * 4);
	evsnd.count = 0;
	evsnd.running = 0;
	(void) virtio_snd_pcm_setup_inst(0, evsnd.stream_id, evsnd.nframes * 4,
	    1920, 2, 5 /* S16 */, 7 /* 48000 */);
	*nframes = evsnd.nframes;
	*bufp = evsnd.buf;
	return (0);
}

static void
evsnd_engine_close(void *arg)
{
	(void)arg;
	mutex_enter(&evsnd.lock);
	evsnd.running = 0;
	cv_broadcast(&evsnd.cv);
	mutex_exit(&evsnd.lock);
	(void) virtio_snd_pcm_start_inst(0, evsnd.stream_id, 0);
	(void) virtio_snd_pcm_release_inst(0, evsnd.stream_id);
}

static int
evsnd_engine_start(void *arg)
{
	(void)arg;
	(void) virtio_snd_pcm_start_inst(0, evsnd.stream_id, 1);
	mutex_enter(&evsnd.lock);
	evsnd.count = 0;
	evsnd.running = 1;
	cv_broadcast(&evsnd.cv);
	mutex_exit(&evsnd.lock);
	return (0);
}

static void
evsnd_engine_stop(void *arg)
{
	(void)arg;
	mutex_enter(&evsnd.lock);
	evsnd.running = 0;
	cv_broadcast(&evsnd.cv);
	mutex_exit(&evsnd.lock);
	(void) virtio_snd_pcm_start_inst(0, evsnd.stream_id, 0);
}

static uint64_t
evsnd_engine_count(void *arg)
{
	(void)arg;
	return (evsnd.count);
}

static int
evsnd_engine_format(void *arg)
{
	(void)arg;
	return (AUDIO_FORMAT_S16_LE);
}

static int
evsnd_engine_channels(void *arg)
{
	(void)arg;
	return (2);
}

static int
evsnd_engine_rate(void *arg)
{
	(void)arg;
	return (48000);
}

static void
evsnd_engine_sync(void *arg, uint_t nframes)
{
	(void)arg; (void)nframes;
}

static audio_engine_ops_t evsnd_engine_ops = {
	AUDIO_ENGINE_VERSION,
	evsnd_engine_open,
	evsnd_engine_close,
	evsnd_engine_start,
	evsnd_engine_stop,
	evsnd_engine_count,
	evsnd_engine_format,
	evsnd_engine_channels,
	evsnd_engine_rate,
	evsnd_engine_sync,
	NULL,
	NULL,
	NULL,
};

static void
evsnd_loop(void *arg)
{
	(void)arg;
	init_mstate(curthread, LMS_SYSTEM);
	for (;;) {
		uint_t off, n;
		uint8_t *tmp;

		mutex_enter(&evsnd.lock);
		while (!evsnd.running && !evsnd.stop)
			cv_wait(&evsnd.cv, &evsnd.lock);
		if (evsnd.stop) {
			mutex_exit(&evsnd.lock);
			break;
		}
		if (evsnd.buf == NULL || evsnd.nframes == 0) {
			mutex_exit(&evsnd.lock);
			delay(drv_usectohz(10000));
			continue;
		}
		off = (uint_t)(evsnd.count % evsnd.nframes);
		n = evsnd.fragfr;
		if (off + n > evsnd.nframes)
			off = 0;
		tmp = kmem_alloc(n * 4, KM_SLEEP);
		bcopy(evsnd.buf + off * 4, tmp, n * 4);
		mutex_exit(&evsnd.lock);
		(void) virtio_snd_pcm_write_inst(0, evsnd.stream_id, tmp, n * 4);
		kmem_free(tmp, n * 4);
		mutex_enter(&evsnd.lock);
		evsnd.count += n;
		(void) cv_timedwait(&evsnd.cv, &evsnd.lock,
		    drv_usectohz(10000));
		mutex_exit(&evsnd.lock);
	}
	thread_exit();
}

/*
 * newproc(defaultcid) calls contract_ctor(), which dereferences ttolwp(curthread);
 * the ddi_attach() thread has no LWP.  Create the pump process from a syscid
 * kernel process first (that path creates an LWP).
 */
static void
evsnd_bootstrap(void *arg)
{
	int error;

	error = newproc((void (*)())evsnd_loop, (caddr_t)arg,
	    defaultcid, minclsyspri, NULL, 0);
	if (error != 0) {
		cmn_err(CE_WARN, "evcore: newproc(snd) failed %d", error);
		exit(CLD_EXITED, 1);
	}
	for (;;)
		delay(drv_usectohz(1000000));
}

static int
evsnd_attach(struct evcore_state *st, struct BarMap *bars)
{
	int perr;

	if (virtio_snd_init_pci_inst(0, &st->hal, bars) != 0) {
		dev_err(st->dip, CE_WARN, "virtio_snd_init_pci (native) failed");
		return (-1);
	}
	evsnd.st = st;
	evsnd.stream_id = 0;
	mutex_init(&evsnd.lock, NULL, MUTEX_DRIVER, NULL);
	cv_init(&evsnd.cv, NULL, CV_DRIVER, NULL);
	evsnd.buf = NULL;
	evsnd.nframes = 0;
	evsnd.fragfr = 480;
	evsnd.count = 0;
	evsnd.running = 0;
	evsnd.stop = 0;

	st->snd_adev = audio_dev_alloc(st->dip, 0);
	if (st->snd_adev == NULL) {
		dev_err(st->dip, CE_WARN, "audio_dev_alloc failed");
		goto bad;
	}
	audio_dev_set_description(st->snd_adev, "Easy Hypervisor virtio-snd");
	audio_dev_set_version(st->snd_adev, "1.0");
	audio_dev_add_info(st->snd_adev, "virtio-snd 48kHz stereo S16 PCM");

	st->snd_engine = audio_engine_alloc(&evsnd_engine_ops, ENGINE_OUTPUT_CAP);
	if (st->snd_engine == NULL) {
		dev_err(st->dip, CE_WARN, "audio_engine_alloc failed");
		audio_dev_free(st->snd_adev);
		st->snd_adev = NULL;
		goto bad;
	}
	audio_engine_set_private(st->snd_engine, st);
	audio_dev_add_engine(st->snd_adev, st->snd_engine);
	audio_dev_add_soft_volume(st->snd_adev);

	if (audio_dev_register(st->snd_adev) != DDI_SUCCESS) {
		dev_err(st->dip, CE_WARN, "audio_dev_register failed");
		audio_dev_remove_engine(st->snd_adev, st->snd_engine);
		audio_engine_free(st->snd_engine);
		st->snd_engine = NULL;
		audio_dev_free(st->snd_adev);
		st->snd_adev = NULL;
		goto bad;
	}

	perr = newproc((void (*)())evsnd_bootstrap, (caddr_t)st,
	    syscid, minclsyspri, NULL, 0);
	if (perr != 0) {
		dev_err(st->dip, CE_WARN, "newproc(snd) failed %d", perr);
		(void) audio_dev_unregister(st->snd_adev);
		audio_dev_remove_engine(st->snd_adev, st->snd_engine);
		audio_engine_free(st->snd_engine);
		st->snd_engine = NULL;
		audio_dev_free(st->snd_adev);
		st->snd_adev = NULL;
		goto bad;
	}
	dev_err(st->dip, CE_NOTE,
	    "virtio-snd registered as native illumos audio device");
	return (0);

bad:
	mutex_destroy(&evsnd.lock);
	cv_destroy(&evsnd.cv);
	virtio_snd_shutdown_inst(0);
	return (-1);
}

static void
evsnd_detach(struct evcore_state *st)
{
	if (st->snd_adev != NULL) {
		(void) audio_dev_unregister(st->snd_adev);
		if (st->snd_engine != NULL) {
			audio_dev_remove_engine(st->snd_adev, st->snd_engine);
			audio_engine_free(st->snd_engine);
			st->snd_engine = NULL;
		}
		audio_dev_free(st->snd_adev);
		st->snd_adev = NULL;
	}
	mutex_enter(&evsnd.lock);
	evsnd.running = 0;
	evsnd.stop = 1;
	cv_broadcast(&evsnd.cv);
	mutex_exit(&evsnd.lock);
	virtio_snd_shutdown_inst(0);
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
	st->stopped = 0;
	st->poll_exited = 0;
	st->blk_inst = -1;

	if (pci_config_setup(dip, &st->pci_h) != DDI_SUCCESS) {
		dev_err(dip, CE_WARN, "pci_config_setup failed");
		mutex_exit(&evcore_attach_lock);
		return (DDI_FAILURE);
	}
	vid = pci_config_get16(st->pci_h, PCI_CONF_VENID);
	did = pci_config_get16(st->pci_h, PCI_CONF_DEVID);
	dev_err(dip, CE_NOTE, "vendor=%x device=%x", vid, did);
	if (vid != 0x1af4 || did < 0x1040 || did > 0x107f) {
		pci_config_teardown(&st->pci_h);
		mutex_exit(&evcore_attach_lock);
		return (DDI_FAILURE);
	}

	if (ev_map_bars(st) != DDI_SUCCESS)
		goto fail;
	if (ev_alloc_dma(st) != DDI_SUCCESS)
		goto fail;

	bzero(&st->hal, sizeof (st->hal));
	st->hal.ctx = st;
	st->hal.mmio_read8 = ev_mmio_read8;
	st->hal.mmio_write8 = ev_mmio_write8;
	st->hal.mmio_read16 = ev_mmio_read16;
	st->hal.mmio_write16 = ev_mmio_write16;
	st->hal.mmio_read32 = ev_mmio_read32;
	st->hal.mmio_write32 = ev_mmio_write32;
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

	if (did == 0x1042) {
		if (evio_blk_attach(st, &bars) != 0)
			goto fail;
		st->blk_mode = 1;
		st->attached = 1;
		evcore_ndev++;
		ddi_report_dev(dip);
		mutex_exit(&evcore_attach_lock);
		return (DDI_SUCCESS);
	}

	if (did == 0x1044) {
		struct EvRngTest t;

		ev_rng_selftest(&st->hal, &bars, &t);
		if (t.init_rc != 0) {
			dev_err(dip, CE_WARN, "virtio_rng_init_pci failed rc=%d", t.init_rc);
			goto fail;
		}
		dev_err(dip, CE_NOTE, "rng feats=0x%llx n1=%d n2=%d data=%02x%02x%02x%02x",
		    (unsigned long long)t.feats, t.n1, t.n2,
		    t.data[0], t.data[1], t.data[2], t.data[3]);
		dev_err(dip, CE_NOTE, t.pass ? "RNG_TEST PASS" : "RNG_TEST FAIL");
		/* Re-init after the selftest shut the device down and feed the kernel
		 * entropy pool (random_add_entropy, illumos crypto framework). */
		if (virtio_rng_init_pci_inst(0, &st->hal, &bars) == 0) {
			uint8_t rnd[64];
			int n = virtio_rng_read_inst(0, rnd, sizeof(rnd));
			if (n > 0) {
				extern void random_add_entropy(void *, uint32_t);
				random_add_entropy(rnd, (uint32_t)n);
				st->rng_mode = 1;
				dev_err(dip, CE_NOTE, "virtio-rng added %d bytes to random(4)", n);
			} else {
				virtio_rng_shutdown_inst(0);
			}
		}
		/*
		 * Do NOT ev_free_dma()/ev_unmap_bars() here: the shared Rust dma_pool
		 * (crates/virtio-core/src/dma_pool.rs) still holds chunks carved out of
		 * this 4 MiB region for the live rng device and for every later device
		 * (evio-channel etc.).  Freeing the region while the pool keeps its
		 * pointers made evcore1 (106a) hang after BAR1 on DMA access.
		 */
		(void) 0;
		pci_config_teardown(&st->pci_h);
		evcore_ndev++;
		mutex_exit(&evcore_attach_lock);
		return (DDI_SUCCESS);
	}

	if (did == 0x1045) {
		struct EvBalloonTest t;

		ev_balloon_selftest(&st->hal, &bars, &t);
		if (t.init_rc != 0) {
			dev_err(dip, CE_WARN, "virtio_balloon_init_pci failed rc=%d", t.init_rc);
			goto fail;
		}
		dev_err(dip, CE_NOTE, "balloon feats=0x%llx num=%u inf=%d actual_inf=%u def=%d actual_def=%u",
		    (unsigned long long)t.feats, t.num_pages, t.inf_rc, t.actual_after_inf,
		    t.def_rc, t.actual_after_def);
		dev_err(dip, CE_NOTE, t.pass ? "BALLOON_TEST PASS" : "BALLOON_TEST FAIL");
		if (virtio_balloon_init_pci(&st->hal, &bars) == 0) {
			int perr;

			st->balloon_stop = 0;
			st->balloon_npages = 0;
			perr = newproc((void (*)())evcore_balloon_bootstrap, (caddr_t)st,
			    syscid, minclsyspri, NULL, 0);
			if (perr == 0) {
				dev_err(dip, CE_NOTE, "virtio-balloon registered as native balloon device");
				st->balloon_mode = 1;
				st->attached = 1;
				evcore_ndev++;
				mutex_exit(&evcore_attach_lock);
				return (DDI_SUCCESS);
			}
			dev_err(dip, CE_WARN, "newproc(balloon) failed %d", perr);
			virtio_balloon_shutdown();
		}
		/* Keep the shared 4 MiB DMA region mapped: the Rust dma_pool still holds chunks
		 * from it for this and later devices (see the 0x1044 branch). */
		pci_config_teardown(&st->pci_h);
		mutex_exit(&evcore_attach_lock);
		return (DDI_SUCCESS);
	}

	if (did == 0x1052) {
		struct EvInputTest t;

		ev_input_selftest(&st->hal, &bars, &t);
		if (t.init_rc != 0) {
			dev_err(dip, CE_WARN, "virtio_input_init_pci failed rc=%d", t.init_rc);
			goto fail;
		}
		dev_err(dip, CE_NOTE, "input name=\"%s\" has_key=%d feats=0x%llx",
		    t.name, t.has_key, (unsigned long long)t.feats);
		dev_err(dip, CE_NOTE, t.pass ? "INPUT_TEST PASS" : "INPUT_TEST FAIL");
		/* Keep the shared 4 MiB DMA region mapped: the Rust dma_pool still holds chunks
		 * from it for this and later devices (see the 0x1044 branch). */
		pci_config_teardown(&st->pci_h);
		st->input_mode = 1;
		st->attached = 1;
		evcore_ndev++;
		mutex_exit(&evcore_attach_lock);
		return (DDI_SUCCESS);
	}
	if (did == 0x106a) {
		struct EvEvioTest t;

		if (evcore_prop_int(dip, "rpc_evio", 1) != 0) {
			rc = evio_channel_init_pci(&st->hal, &bars);
			if (rc != 0) {
				dev_err(dip, CE_WARN, "evio_channel_init_pci failed rc=%d", rc);
				goto fail;
			}
			rc = evio_channel_connect(1);
			for (i = 0; rc == 0 && i < 2000; i++) {
				(void) evio_channel_poll();
				if (evio_channel_state() == 2)
					break;
				drv_usecwait(1000);
			}
			if (rc != 0 || evio_channel_state() != 2) {
				dev_err(dip, CE_WARN, "evio-channel connect failed rc=%d state=%d",
				    rc, evio_channel_state());
				goto fail;
			}
			rc = virtio_rpc_init(&evcore_ops, (const uint8_t *)"illumos",
			    (const uint8_t *)"fileos-illumos-1");
			if (rc != 0) {
				dev_err(dip, CE_WARN, "virtio_rpc_init failed rc=%d", rc);
				goto fail;
			}
			st->rpc_evio = 1;
			if (evcore_start_poll(st) != 0) {
				dev_err(dip, CE_WARN, "evcore_start_poll failed");
				goto fail;
			}
			st->attached = 1;
			evcore_ndev++;
			ddi_report_dev(dip);
			dev_err(dip, CE_NOTE, "EVRP RPC server running on evio-channel");
			mutex_exit(&evcore_attach_lock);
			return (DDI_SUCCESS);
		}
		ev_evio_selftest(&st->hal, &bars, &t);
		if (t.ch_init_rc != 0) {
			dev_err(dip, CE_WARN, "evio_channel_init_pci failed rc=%d", t.ch_init_rc);
			goto fail;
		}
		dev_err(dip, CE_NOTE, "evio-channel state=%d send=%d recv=%d data=%.32s",
		    t.state, t.send_rc, t.recv_rc, t.data);
		dev_err(dip, CE_NOTE, t.ch_pass ? "EVIO_CHANNEL_TEST PASS" : "EVIO_CHANNEL_TEST FAIL");
		ev_unmap_bars(st);
		st->evio_mode = 1;
		mutex_exit(&evcore_attach_lock);
		return (DDI_SUCCESS);
	}
	if (did == 0x1050) {
		struct EvioGpuTest t;

		ev_gpu_selftest(&st->hal, &bars, &t);
		if (t.init_rc != 0) {
			dev_err(dip, CE_WARN, "virtio_gpu_init_pci failed rc=%d", t.init_rc);
			goto fail;
		}
		dev_err(dip, CE_NOTE, "gpu disp=%ux%u fb=%ux%u flush=%d",
		    t.disp_w, t.disp_h, t.width, t.height, t.flush_rc);
		dev_err(dip, CE_NOTE, t.pass ? "GPU_TEST PASS" : "GPU_TEST FAIL");
		/* Keep the shared 4 MiB DMA region mapped: the Rust dma_pool still holds
		 * chunks from it for the later devices (evio-channel etc.), as in 0x1044. */
		pci_config_teardown(&st->pci_h);
		st->gpu_mode = 1;
		st->attached = 1;
		evcore_ndev++;
		mutex_exit(&evcore_attach_lock);
		return (DDI_SUCCESS);
	}
	if (did == 0x1059) {
		struct EvSndTest t;

		ev_snd_selftest(&st->hal, &bars, &t);
		if (t.init_rc != 0) {
			dev_err(dip, CE_WARN, "virtio_snd_init_pci failed rc=%d", t.init_rc);
			goto fail;
		}
		dev_err(dip, CE_NOTE, "snd streams=%u dir=%u setup=%d play=%d",
		    t.streams, t.direction, t.setup_rc, t.play_rc);
		dev_err(dip, CE_NOTE, t.pass ? "SND_TEST PASS" : "SND_TEST FAIL");
		if (evsnd_attach(st, &bars) != 0)
			goto fail;
		st->snd_mode = 1;
		st->attached = 1;
		evcore_ndev++;
		ddi_report_dev(dip);
		mutex_exit(&evcore_attach_lock);
		return (DDI_SUCCESS);
	}
	if (did == 0x106b) {
		struct EvEvioTest t;
		int rpc_evio = evcore_prop_int(dip, "rpc_evio", 1);

		/* Always run the shmem selftest so EVRP-over-evio mode still has
		 * same-round evidence for the 106b device. */
		ev_evio_selftest(&st->hal, &bars, &t);
		if (t.shm_init_rc != 0) {
			dev_err(dip, CE_WARN, "evio_shmem_init_pci failed rc=%d", t.shm_init_rc);
			goto fail;
		}
		dev_err(dip, CE_NOTE, "evio-shmem base=%llx size=%llu notify=%d",
		    (unsigned long long)t.shm_base, (unsigned long long)t.shm_size, t.shm_notify_rc);
		dev_err(dip, CE_NOTE, t.shm_pass ? "EVIO_SHMEM_TEST PASS" : "EVIO_SHMEM_TEST FAIL");
		ev_unmap_bars(st);
		st->evio_mode = 1;
		mutex_exit(&evcore_attach_lock);
		(void)rpc_evio;
		return (DDI_SUCCESS);
	}

	rc = virtio_serial_init_pci(&st->hal, &bars);
	if (rc != 0) {
		dev_err(dip, CE_WARN, "virtio_serial_init_pci failed rc=%d", rc);
		goto fail;
	}
	dev_err(dip, CE_NOTE, "virtio-serial core initialised");

	for (i = 0; i < 2000; i++) {
		virtio_serial_poll();
		st->port = virtio_serial_port();
		if (st->port > 0)
			break;
		drv_usecwait(1000);
	}
	dev_err(dip, CE_NOTE, "port=%d", st->port);
	if (st->port <= 0)
		goto fail;

	rc = virtio_rpc_init(&evcore_ops, (const uint8_t *)"illumos",
	    (const uint8_t *)"fileos-illumos-1");
	if (rc != 0) {
		dev_err(dip, CE_WARN, "virtio_rpc_init failed rc=%d", rc);
		goto fail;
	}

	/*
	 * No dedicated kthread API is exported to modules; the poll loop runs as this instance's
	 * taskqueue worker. attach() returns immediately.
	 */
	if (evcore_start_poll(st) != 0) {
		dev_err(dip, CE_WARN, "evcore_start_poll failed");
		goto fail;
	}
	st->attached = 1;
	evcore_ndev++;
	ddi_report_dev(dip);
	dev_err(dip, CE_NOTE, "RPC server running on virtio-serial port %d", st->port);
	mutex_exit(&evcore_attach_lock);
	return (DDI_SUCCESS);

fail:
	ev_unmap_bars(st);
	ev_free_dma(st);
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
	if (st->blk_mode)
		evio_blk_detach(st);
	if (st->balloon_mode) {
		mutex_enter(&st->lock);
		st->balloon_stop = 1;
		cv_broadcast(&st->cv);
		mutex_exit(&st->lock);
		delay(drv_usectohz(300000));
		for (int i = st->balloon_npages - 1; i >= 0; i--) {
			uint32_t pfnu = (uint32_t)hat_getpfnum(kas.a_hat,
			    (caddr_t)st->balloon_va[i]);

			(void)virtio_balloon_deflate(&pfnu, 1);
			kmem_free(st->balloon_va[i], PAGESIZE);
		}
		st->balloon_npages = 0;
		virtio_balloon_shutdown();
		st->balloon_mode = 0;
	}
	if (st->snd_mode)
		evsnd_detach(st);
	if (st->blk_mode || st->rng_mode || st->balloon_mode ||
	    st->input_mode || st->gpu_mode ||
	    st->snd_mode || st->evio_mode) {
		st->blk_mode = 0;
		st->input_mode = 0;
		st->gpu_mode = 0;
		st->snd_mode = 0;
		st->evio_mode = 0;
		st->rng_mode = 0;
		st->balloon_mode = 0;
		evcore_ndev--;
		mutex_exit(&evcore_attach_lock);
		return (DDI_SUCCESS);
	}
	if (st->attached) {
		/*
		 * The EVRP RPC server is running on this device: refuse detach so the poll
		 * process, BAR mappings and DMA stay alive until reboot.
		 */
		mutex_exit(&evcore_attach_lock);
		return (DDI_FAILURE);
	}
	st->attached = 0;
	if (st->port > 0) {
		virtio_serial_shutdown();
		st->port = 0;
	}
	ev_unmap_bars(st);
	ev_free_dma(st);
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
	struct evcore_state *st;
	dev_info_t *devinfo;
	int inst;

	/* Block device minors: resolve the unit back to its dev_info. */
	st = evio_blk_sc((dev_t)(uintptr_t)arg);
	if (st == NULL && ev_audio_getinfo != NULL)
		return (ev_audio_getinfo(dip, infocmd, arg, result));
	devinfo = (st != NULL) ? st->dip : dip;
	if (devinfo == NULL) {
		*result = NULL;
		return (DDI_FAILURE);
	}
	inst = ddi_get_instance(devinfo);
	switch (infocmd) {
	case DDI_INFO_DEVT2DEVINFO:
		*result = devinfo;
		return (DDI_SUCCESS);
	case DDI_INFO_DEVT2INSTANCE:
		*result = (void *)(uintptr_t)inst;
		return (DDI_SUCCESS);
	default:
		*result = NULL;
		return (DDI_FAILURE);
	}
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
	.devo_cb_ops = &evcore_cb_ops,
	.devo_bus_ops = NULL,
	.devo_power = NULL,
	.devo_quiesce = ddi_quiesce_not_supported,
};

static struct modldrv evcore_modldrv = {
	.drv_modops = &mod_driverops,
	.drv_linkinfo = "Easy Hypervisor Rust core virtio-serial/blk",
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
	audio_init_ops(&evcore_ops_dev, "evcore");
	ev_audio_cb_ops = evcore_ops_dev.devo_cb_ops;
	ev_audio_getinfo = evcore_ops_dev.devo_getinfo;
	evcore_ops_dev.devo_cb_ops = &evcore_cb_ops;
	evcore_ops_dev.devo_getinfo = evcore_getinfo;
	err = mod_install(&evcore_modlinkage);
	if (err != 0) {
		evcore_ops_dev.devo_cb_ops = ev_audio_cb_ops;
		evcore_ops_dev.devo_getinfo = ev_audio_getinfo;
		audio_fini_ops(&evcore_ops_dev);
		mutex_destroy(&evcore_dma_lock);
		mutex_destroy(&evcore_attach_lock);
	}
	return (err);
}

int
_fini(void)
{
	int err;

	if (evcore_ndev > 0)
		return (EBUSY);
	err = mod_remove(&evcore_modlinkage);
	if (err == 0) {
		evcore_ops_dev.devo_cb_ops = ev_audio_cb_ops;
		evcore_ops_dev.devo_getinfo = ev_audio_getinfo;
		audio_fini_ops(&evcore_ops_dev);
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
