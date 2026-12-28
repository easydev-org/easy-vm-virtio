/*
 * Linux kernel module shim for the portable Rust virtio core (virtio-core, no_std staticlib).
 *
 * A loadable PCI driver (`evcore.ko`) that takes the modern virtio-serial function
 * (QEMU `virtio-serial-pci-non-transitional`, PCI 1af4:1043) from the in-tree `virtio_pci`
 * driver, implements the C `HalTable` (PCI config space, pci_iomap'd BARs, coherent DMA,
 * ktime/udelay) and drives the device with the Rust core, serving the private EVRP RPC
 * protocol over the named port using kernel VFS calls.
 *
 * Processes are spawned with call_usermodehelper() from a per-job kernel thread; stdout/stderr
 * are redirected to /tmp files (the appliance mounts tmpfs on /tmp) and polled by proc_poll().
 *
 * Build: make KDIR=<configured linux-7.3.x tree> (see Makefile). Load with `insmod evcore.ko`.
 */
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/init.h>
#include <linux/pci.h>
#include <linux/io.h>
#include <linux/dma-mapping.h>
#include <linux/kthread.h>
#include <linux/delay.h>
#include <linux/sched.h>
#include <linux/sched/task.h>
#include <linux/timekeeping.h>
#include <linux/fs.h>
#include <linux/namei.h>
#include <linux/file.h>
#include <linux/filelock.h>
#include <linux/wait.h>
#include <linux/fdtable.h>
#include <linux/fs_struct.h>
#include <linux/umh.h>
#include <linux/slab.h>
#include <linux/mutex.h>
#include <linux/pid.h>
#include <linux/signal.h>
#include <linux/reboot.h>
#include <linux/stat.h>
#include <linux/cred.h>
#include <linux/string.h>
#include <linux/err.h>
#include <linux/uaccess.h>
#include <linux/version.h>
#include <linux/blk-mq.h>
#include <linux/blkdev.h>
#include <linux/bio.h>
#include <linux/netdevice.h>
#include <linux/etherdevice.h>
#include <linux/if_ether.h>
#include <linux/skbuff.h>
#include <linux/random.h>

#include "evcore_abi.h"

#define EVCORE_BARS 6
#define EVCORE_MAX_JOBS 16

struct evcore_dev {
	struct pci_dev *pdev;
	void __iomem *bar_va[EVCORE_BARS];
	int bars_requested;
	struct HalTable hal;
	int port;
	struct task_struct *thread;
	int running;
	struct mutex lock;
};

/* Phase I: virtio-gpu framebuffer with dirty-band flush (16-row bands, adjacent dirty
 * bands coalesced into row ranges sent via virtio_gpu_flush_rect). */
#define EVIO_GPU_BAND_H 16
#define EVIO_GPU_MAX_PORTS 1

struct evio_gpu_dev {
	/* Must be first: evcore_fill_hal()/h_pci_read_config() expect an evcore_dev
	 * at hal.ctx. */
	struct evcore_dev base;
	void __iomem *bar_va[EVCORE_BARS];
	int bars_requested;
	struct HalTable hal;
	struct task_struct *thread;
	volatile int stop;
	int running;
	uint32_t width, height, stride, band_count;
	uint64_t *band_hash;
	uint8_t *band_dirty;
	struct mutex lock;
	uint32_t flushes;
	uint32_t dirty_bands;
};

/* Per-device HAL context used for the block/net drivers (they do not write to evcore_dev). */
struct evcore_hal_ctx {
	struct pci_dev *pdev;
};
struct evcore_job {
	int used;
	int slot;
	volatile int started;
	volatile int exited;
	int code;
	int sig;
	volatile pid_t pid;
	u64 out_off;
	u64 err_off;
	char outpath[64];
	char errpath[64];
	char *cwd;
	char *path;
	char *argv[20];
	char *envp[20];
	int argc;
	int envc;
	struct subprocess_info *info;
	struct task_struct *waiter;
	struct evcore_dev *dev;
};

static struct evcore_dev *evcore_dev;
static struct evcore_job evcore_jobs[EVCORE_MAX_JOBS];
static DEFINE_MUTEX(evcore_jobs_lock);
static volatile int evcore_shutdown_mode = -1;

/* ---- HAL implementation ---- */

static uint32_t h_pci_read_config(void *ctx, uint16_t off, uint8_t len)
{
	struct evcore_dev *sc = ctx;
	u32 v = 0;

	switch (len) {
	case 1:
		pci_read_config_byte(sc->pdev, off, (u8 *)&v);
		return v & 0xff;
	case 2:
		pci_read_config_word(sc->pdev, off, (u16 *)&v);
		return v & 0xffff;
	default:
		pci_read_config_dword(sc->pdev, off, &v);
		return v;
	}
}

static void h_pci_write_config(void *ctx, uint16_t off, uint8_t len, uint32_t v)
{
	struct evcore_dev *sc = ctx;

	switch (len) {
	case 1:
		pci_write_config_byte(sc->pdev, off, (u8)v);
		break;
	case 2:
		pci_write_config_word(sc->pdev, off, (u16)v);
		break;
	default:
		pci_write_config_dword(sc->pdev, off, v);
		break;
	}
}

static int h_dma_alloc(void *ctx, size_t len, size_t align, struct DmaBuf *out)
{
	struct evcore_dev *sc = ctx;
	size_t sz;
	dma_addr_t dma;
	void *p;

	if (len == 0)
		return 0;
	if (align < 4096)
		align = 4096;
	sz = round_up(len, 4096);
	p = dma_alloc_attrs(&sc->pdev->dev, sz, &dma, GFP_KERNEL, 0);
	if (!p)
		return 0;
	memset(p, 0, sz);
	out->virt = p;
	out->dma = (uint64_t)dma;
	out->len = sz;
	return 1;
}

static void h_dma_free(void *ctx, const struct DmaBuf *b)
{
	struct evcore_dev *sc = ctx;

	if (b && b->virt)
		dma_free_attrs(&sc->pdev->dev, b->len, b->virt, (dma_addr_t)b->dma, 0);
}

static void h_dma_sync_for_device(void *ctx, const struct DmaBuf *b)
{
	(void)ctx;
	(void)b;
	mb();
}

static void h_dma_sync_for_cpu(void *ctx, const struct DmaBuf *b)
{
	(void)ctx;
	(void)b;
	mb();
}

static uint64_t h_now_us(void *ctx)
{
	struct timespec64 ts;

	(void)ctx;
	ktime_get_ts64(&ts);
	return (uint64_t)ts.tv_sec * 1000000ULL + (uint64_t)ts.tv_nsec / 1000ULL;
}

static void h_delay_us(void *ctx, uint32_t us)
{
	(void)ctx;
	if (us >= 1000)
		usleep_range_state(us, us + 100, TASK_UNINTERRUPTIBLE);
	else
		udelay(us);
}

static size_t h_page_size(void *ctx)
{
	(void)ctx;
	return 4096;
}

static void h_log(void *ctx, uint8_t level, const uint8_t *msg, size_t len)
{
	char buf[200];
	size_t n;

	(void)ctx;
	(void)level;
	n = len < sizeof(buf) - 1 ? len : sizeof(buf) - 1;
	memcpy(buf, msg, n);
	buf[n] = 0;
	pr_info("evcore: %s\n", buf);
}

/* ---- FileOpsTable implementation over kernel VFS ---- */

static int32_t ops_read_file(void *ctx, const uint8_t *path, size_t plen,
			     uint64_t off, uint8_t *buf, size_t len)
{
	char p[512];
	struct file *f;
	loff_t pos = (loff_t)off;
	ssize_t n;

	(void)ctx;
	if (ev_path(path, plen, p, sizeof(p)) < 0)
		return -EINVAL;
	f = filp_open(p, O_RDONLY, 0);
	if (IS_ERR(f))
		return -ENOENT;
	n = kernel_read(f, buf, len, &pos);
	filp_close(f, NULL);
	if (n < 0)
		return -EIO;
	return (int32_t)n;
}

static int32_t ops_write_file(void *ctx, const uint8_t *path, size_t plen,
			      uint64_t off, const uint8_t *data, size_t len)
{
	char p[512];
	struct file *f;
	loff_t pos = (loff_t)off;
	ssize_t n;

	(void)ctx;
	if (ev_path(path, plen, p, sizeof(p)) < 0)
		return -EINVAL;
	f = filp_open(p, O_WRONLY | O_CREAT, 0644);
	if (IS_ERR(f))
		return -ENOENT;
	n = kernel_write(f, data, len, &pos);
	filp_close(f, NULL);
	if (n < 0)
		return -EIO;
	return (int32_t)n;
}

static int32_t ops_stat_file(void *ctx, const uint8_t *path, size_t plen,
			     uint64_t *size, uint32_t *mode, uint64_t *mtime,
			     uint8_t *is_dir, uint8_t *symlink)
{
	char p[512];
	struct path kp;
	struct kstat st;
	int err;

	(void)ctx;
	if (ev_path(path, plen, p, sizeof(p)) < 0)
		return -EINVAL;
	err = kern_path(p, 0, &kp);
	if (err)
		return err;
	err = vfs_getattr(&kp, &st, STATX_BASIC_STATS, 0);
	path_put(&kp);
	if (err)
		return err;
	*size = (uint64_t)st.size;
	*mode = (uint32_t)st.mode;
	*mtime = (uint64_t)st.mtime.tv_sec;
	*is_dir = S_ISDIR(st.mode) ? 1 : 0;
	*symlink = S_ISLNK(st.mode) ? 1 : 0;
	return 0;
}

struct evcore_list_ctx {
	struct dir_context ctx;
	uint8_t *out;
	size_t cap;
	size_t pos;
	uint32_t count;
};

static bool evcore_filldir(struct dir_context *ctx, const char *name, int namlen,
			   loff_t offset, u64 ino, unsigned int d_type)
{
	struct evcore_list_ctx *lc = container_of(ctx, struct evcore_list_ctx, ctx);
	uint32_t l;

	(void)offset;
	(void)ino;
	(void)d_type;
	if (namlen <= 0)
		return true;
	if (namlen == 1 && name[0] == '.')
		return true;
	if (namlen == 2 && name[0] == '.' && name[1] == '.')
		return true;
	if (lc->pos + 4 + (size_t)namlen > lc->cap)
		return false;
	l = (uint32_t)namlen;
	memcpy(lc->out + lc->pos, &l, 4);
	lc->pos += 4;
	memcpy(lc->out + lc->pos, name, namlen);
	lc->pos += namlen;
	lc->count++;
	return true;
}

static int32_t ops_list_dir(void *ctx, const uint8_t *path, size_t plen,
			    uint8_t *out, size_t cap)
{
	char p[512];
	struct file *f;
	struct evcore_list_ctx lc;
	int err;

	(void)ctx;
	if (ev_path(path, plen, p, sizeof(p)) < 0)
		return -EINVAL;
	if (cap < 4)
		return -EINVAL;
	f = filp_open(p, O_RDONLY | O_DIRECTORY, 0);
	if (IS_ERR(f))
		return -ENOENT;
	memset(&lc, 0, sizeof(lc));
	lc.ctx.actor = evcore_filldir;
	lc.ctx.pos = 0;
	lc.ctx.count = INT_MAX;
	lc.out = out;
	lc.cap = cap;
	lc.pos = 4;
	lc.count = 0;
	err = iterate_dir(f, &lc.ctx);
	filp_close(f, NULL);
	if (err)
		return err;
	memcpy(out, &lc.count, 4);
	return (int32_t)lc.pos;
}

static int evcore_rm(const char *p)
{
	struct path kp;
	struct dentry *parent, *d;
	struct delegated_inode di = { };
	int err;

	err = kern_path(p, 0, &kp);
	if (err)
		return err;
	parent = dget_parent(kp.dentry);
	d = start_removing_dentry(parent, kp.dentry);
	if (IS_ERR(d)) {
		err = PTR_ERR(d);
	} else if (d_is_dir(d)) {
		err = vfs_rmdir(mnt_idmap(kp.mnt), d_inode(parent), d, &di);
		end_dirop(d);
	} else {
		err = vfs_unlink(mnt_idmap(kp.mnt), d_inode(parent), d, &di);
		end_dirop(d);
	}
	if (is_delegated(&di))
		err = break_deleg_wait(&di);
	dput(parent);
	path_put(&kp);
	return err;
}

static int evcore_delete(const char *p, int recursive)
{
	struct file *f;
	uint8_t *buf;
	int32_t n;
	int err;

	if (!recursive)
		return evcore_rm(p);
	f = filp_open(p, O_RDONLY | O_DIRECTORY | O_NOFOLLOW, 0);
	if (IS_ERR(f))
		return evcore_rm(p);
	buf = kmalloc(8192, GFP_KERNEL);
	if (!buf) {
		filp_close(f, NULL);
		return -ENOMEM;
	}
	{
		struct evcore_list_ctx lc;

		memset(&lc, 0, sizeof(lc));
		lc.ctx.actor = evcore_filldir;
		lc.ctx.count = INT_MAX;
		lc.out = buf;
		lc.cap = 8192;
		lc.pos = 4;
		err = iterate_dir(f, &lc.ctx);
		filp_close(f, NULL);
		if (err) {
			kfree(buf);
			return err;
		}
		memcpy(buf, &lc.count, 4);
		n = (int32_t)lc.pos;
	}
	{
		int32_t off = 4;
		uint32_t i, cnt;
		char sub[512];

		memcpy(&cnt, buf, 4);
		for (i = 0; i < cnt && off + 4 <= n; i++) {
			uint32_t l;
			size_t plen = strlen(p);

			memcpy(&l, buf + off, 4);
			off += 4;
			if (off + (int32_t)l > n)
				break;
			if (plen + 1 + l + 1 > sizeof(sub))
				break;
			memcpy(sub, p, plen);
			sub[plen] = '/';
			memcpy(sub + plen + 1, buf + off, l);
			sub[plen + 1 + l] = 0;
			off += (int32_t)l;
			evcore_delete(sub, 1);
		}
	}
	kfree(buf);
	return evcore_rm(p);
}

static int32_t ops_delete_file(void *ctx, const uint8_t *path, size_t plen, uint8_t recursive)
{
	char p[512];

	(void)ctx;
	if (ev_path(path, plen, p, sizeof(p)) < 0)
		return -EINVAL;
	return evcore_delete(p, recursive != 0);
}

static int32_t ops_shutdown(void *ctx, uint8_t mode)
{
	(void)ctx;
	evcore_shutdown_mode = (int)mode;
	return 0;
}

/* ---- process spawning via call_usermodehelper ---- */

static void evcore_job_free_strings(struct evcore_job *j)
{
	int i;

	if (j->cwd) { kfree(j->cwd); j->cwd = NULL; }
	if (j->path) { kfree(j->path); j->path = NULL; }
	for (i = 0; i < 20; i++) {
		if (j->argv[i]) { kfree(j->argv[i]); j->argv[i] = NULL; }
		if (j->envp[i]) { kfree(j->envp[i]); j->envp[i] = NULL; }
	}
}

static int evcore_umh_init(struct subprocess_info *info, struct cred *new)
{
	struct evcore_job *j = info->data;

	(void)new;
	j->pid = current->pid;
	smp_wmb();
	j->started = 1;
	return 0;
}

static int evcore_waiter(void *arg)
{
	struct evcore_job *j = arg;
	int ret, code = 127, sig = 0;

	ret = call_usermodehelper_exec(j->info, UMH_WAIT_PROC);
	if (ret >= 0) {
		int st = ret;

		if ((st & 0x7f) == 0) {
			code = (st >> 8) & 0xff;
			sig = 0;
		} else if ((st & 0x7f) != 0x7f) {
			code = -1;
			sig = st & 0x7f;
		} else {
			code = 127;
			sig = 0;
		}
	}
	mutex_lock(&evcore_jobs_lock);
	j->code = code;
	j->sig = sig;
	smp_wmb();
	j->exited = 1;
	mutex_unlock(&evcore_jobs_lock);
	evcore_job_free_strings(j);
	return 0;
}

static char *evcore_strndup(const uint8_t *p, size_t n)
{
	char *s = kmalloc(n + 1, GFP_KERNEL);

	if (!s)
		return NULL;
	memcpy(s, p, n);
	s[n] = 0;
	return s;
}

static int32_t ops_proc_spawn(void *ctx, const uint8_t *shell, size_t shell_len,
			      const struct EvrpStr *argv, size_t argc,
			      const uint8_t *cwd, size_t cwd_len,
			      const struct EvrpStr *env, size_t envc,
			      uint32_t timeout_sec, uint64_t *out_pid)
{
	struct evcore_job *j = NULL;
	int slot, i, ret, tries;

	(void)ctx;
	(void)timeout_sec;
	if (shell_len > 0 && argc > 0)
		argc = 0;
	if (argc > 17 || envc > 17)
		return -E2BIG;

	mutex_lock(&evcore_jobs_lock);
	for (slot = 0; slot < EVCORE_MAX_JOBS; slot++) {
		if (!evcore_jobs[slot].used) {
			j = &evcore_jobs[slot];
			memset(j, 0, sizeof(*j));
			j->used = 1;
			j->slot = slot;
			break;
		}
	}
	mutex_unlock(&evcore_jobs_lock);
	if (!j)
		return -EAGAIN;

	snprintf(j->outpath, sizeof(j->outpath), "/tmp/.evcore-%d.out", slot);
	snprintf(j->errpath, sizeof(j->errpath), "/tmp/.evcore-%d.err", slot);
	{
		char *script;
		char qcwd[600];
		size_t ql = 0;
		size_t k;
		int is_shell = shell_len > 0;

		qcwd[0] = 0;
		if (cwd_len > 0) {
			qcwd[ql++] = 'c'; qcwd[ql++] = 'd'; qcwd[ql++] = ' '; qcwd[ql++] = '-'; qcwd[ql++] = '-'; qcwd[ql++] = ' ';
			qcwd[ql++] = '\'';
			for (k = 0; k < cwd_len && ql < sizeof(qcwd) - 40; k++) {
				if (cwd[k] == '\'') {
					qcwd[ql++] = '\''; qcwd[ql++] = '\\'; qcwd[ql++] = '\'';
				} else {
					qcwd[ql++] = (char)cwd[k];
				}
			}
			qcwd[ql++] = '\'';
			qcwd[ql++] = ' '; qcwd[ql++] = '&'; qcwd[ql++] = '&'; qcwd[ql++] = ' ';
			qcwd[ql] = 0;
		}
		j->path = kstrdup("/bin/sh", GFP_KERNEL);
		if (!j->path) { ret = -ENOMEM; goto fail; }
		if (is_shell) {
			/* cd <cwd> && exec /bin/sh -c "<shell>" < /dev/null > out 2> err */
			const char *fmt = "%sexec /bin/sh -c \"$1\" < /dev/null > %s 2> %s";
			size_t need = ql + strlen(fmt) + strlen(j->outpath) + strlen(j->errpath) + 64;

			script = kmalloc(need, GFP_KERNEL);
			if (!script) { ret = -ENOMEM; goto fail; }
			snprintf(script, need, fmt, qcwd, j->outpath, j->errpath);
			j->argv[0] = kstrdup("/bin/sh", GFP_KERNEL);
			j->argv[1] = kstrdup("-c", GFP_KERNEL);
			j->argv[2] = script;
			j->argv[3] = kstrdup("evcore", GFP_KERNEL);
			j->argv[4] = evcore_strndup(shell, shell_len);
			if (!j->argv[0] || !j->argv[1] || !j->argv[3] || !j->argv[4]) { ret = -ENOMEM; goto fail; }
			j->argv[5] = NULL;
			j->argc = 5;
		} else if (argc > 0) {
			/* cd <cwd> && exec "$@" < /dev/null > out 2> err */
			const char *fmt = "%sexec \"$@\" < /dev/null > %s 2> %s";
			size_t need = ql + strlen(fmt) + strlen(j->outpath) + strlen(j->errpath) + 64;

			script = kmalloc(need, GFP_KERNEL);
			if (!script) { ret = -ENOMEM; goto fail; }
			snprintf(script, need, fmt, qcwd, j->outpath, j->errpath);
			j->argv[0] = kstrdup("/bin/sh", GFP_KERNEL);
			j->argv[1] = kstrdup("-c", GFP_KERNEL);
			j->argv[2] = script;
			j->argv[3] = kstrdup("evcore", GFP_KERNEL);
			if (!j->argv[0] || !j->argv[1] || !j->argv[3]) { ret = -ENOMEM; goto fail; }
			if (argc > 15) { ret = -E2BIG; goto fail; }
			for (i = 0; i < (int)argc; i++) {
				j->argv[4 + i] = evcore_strndup(argv[i].p, argv[i].len);
				if (!j->argv[4 + i]) { ret = -ENOMEM; goto fail; }
			}
			j->argv[4 + argc] = NULL;
			j->argc = (int)(4 + argc);
		} else {
			ret = -EINVAL;
			goto fail;
		}
	}
	for (i = 0; i < (int)envc; i++) {
		j->envp[i] = evcore_strndup(env[i].p, env[i].len);
		if (!j->envp[i]) { ret = -ENOMEM; goto fail; }
	}
	j->envc = (int)envc;
	{
		int have_path = 0, have_home = 0;

		for (i = 0; i < j->envc; i++) {
			if (strncmp(j->envp[i], "PATH=", 5) == 0)
				have_path = 1;
			if (strncmp(j->envp[i], "HOME=", 5) == 0)
				have_home = 1;
		}
		/* argv/envp array is 20 entries: the trailing NULL needs one slot, so the
		 * defaults may only be appended when there is room for them + NULL. */
		if (!have_path && j->envc < 18) {
			j->envp[j->envc] = kstrdup("PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin", GFP_KERNEL);
			if (!j->envp[j->envc]) { ret = -ENOMEM; goto fail; }
			j->envc++;
		}
		if (!have_home && j->envc < 19) {
			j->envp[j->envc] = kstrdup("HOME=/root", GFP_KERNEL);
			if (!j->envp[j->envc]) { ret = -ENOMEM; goto fail; }
			j->envc++;
		}
		j->envp[j->envc] = NULL;
	}

	j->info = call_usermodehelper_setup(j->path, j->argv, j->envp, GFP_KERNEL,
					    evcore_umh_init, NULL, j);
	if (!j->info) { ret = -ENOMEM; goto fail; }
	j->waiter = kthread_create_on_node(evcore_waiter, j, NUMA_NO_NODE, "evcore-job");
	if (IS_ERR(j->waiter)) {
		ret = PTR_ERR(j->waiter);
		j->waiter = NULL;
		goto fail;
	}
	wake_up_process(j->waiter);

	for (tries = 0; tries < 5000; tries++) {
		if (j->started)
			break;
		if (j->exited)
			break;
		msleep(1);
	}
	if (!j->started && !j->exited) {
		ret = -ETIMEDOUT;
		goto fail;
	}
	if (!j->started) {
		/* exec failed before init callback (e.g. bad interpreter path) */
		ret = -ENOENT;
		goto fail;
	}
	*out_pid = (uint64_t)(uint32_t)j->pid;
	return 0;
fail:
	mutex_lock(&evcore_jobs_lock);
	j->used = 0;
	mutex_unlock(&evcore_jobs_lock);
	evcore_job_free_strings(j);
	return ret;
}

static int32_t ops_proc_poll(void *ctx, uint64_t pid, uint8_t *out, size_t outcap,
			     size_t *outlen, uint8_t *err, size_t errcap, size_t *errlen,
			     uint8_t *exited, int32_t *code, int32_t *sig)
{
	struct evcore_job *j = NULL;
	int i;
	int32_t ret = 0;

	(void)ctx;
	*outlen = 0;
	*errlen = 0;
	*exited = 0;
	*code = 0;
	*sig = 0;
	mutex_lock(&evcore_jobs_lock);
	for (i = 0; i < EVCORE_MAX_JOBS; i++) {
		if (evcore_jobs[i].used && evcore_jobs[i].started &&
		    (uint64_t)(uint32_t)evcore_jobs[i].pid == pid) {
			j = &evcore_jobs[i];
			break;
		}
	}
	if (!j) {
		mutex_unlock(&evcore_jobs_lock);
		return -ESRCH;
	}
	{
		u64 ooff = j->out_off, eoff = j->err_off;
		int done = j->exited;

		mutex_unlock(&evcore_jobs_lock);
		if (outcap > 0) {
			struct file *f = filp_open(j->outpath, O_RDONLY, 0);

			if (!IS_ERR(f)) {
				loff_t pos = (loff_t)ooff;
				ssize_t n = kernel_read(f, out, outcap, &pos);

				filp_close(f, NULL);
				if (n > 0) {
					*outlen = (size_t)n;
					j->out_off = (u64)pos;
				}
			}
		}
		if (errcap > 0) {
			struct file *f = filp_open(j->errpath, O_RDONLY, 0);

			if (!IS_ERR(f)) {
				loff_t pos = (loff_t)eoff;
				ssize_t n = kernel_read(f, err, errcap, &pos);

				filp_close(f, NULL);
				if (n > 0) {
					*errlen = (size_t)n;
					j->err_off = (u64)pos;
				}
			}
		}
		mutex_lock(&evcore_jobs_lock);
		if (done) {
			*exited = 1;
			*code = j->code;
			*sig = j->sig;
			j->used = 0;
		}
		mutex_unlock(&evcore_jobs_lock);
	}
	return ret;
}

static int32_t ops_proc_kill(void *ctx, uint64_t pid)
{
	struct pid *p;
	int ret;

	(void)ctx;
	p = find_get_pid((pid_t)pid);
	if (!p)
		return -ESRCH;
	ret = kill_pid(p, SIGKILL, 1);
	put_pid(p);
	return ret ? ret : 0;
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
};

/* ---- worker thread ---- */

static int evcore_thread(void *arg)
{
	struct evcore_dev *sc = arg;

	/* kthreads inherit kthreadd's fs (usually NULL): adopt the initial task's
	 * filesystem context (init_fs via init_task.fs) so path lookups resolve
	 * against the real root. */
	extern struct task_struct init_task;
	struct fs_struct *userspace_init_fs = init_task.fs;
	if (userspace_init_fs && current->fs) {
		struct path root, pwd;

		read_seqlock_excl(&userspace_init_fs->seq);
		root = userspace_init_fs->root;
		pwd = userspace_init_fs->pwd;
		path_get(&root);
		path_get(&pwd);
		read_sequnlock_excl(&userspace_init_fs->seq);
		write_seqlock(&current->fs->seq);
		{
			struct path old_root = current->fs->root;
			struct path old_pwd = current->fs->pwd;

			current->fs->root = root;
			current->fs->pwd = pwd;
			write_sequnlock(&current->fs->seq);
			if (old_root.dentry)
				path_put(&old_root);
			if (old_pwd.dentry)
				path_put(&old_pwd);
		}
		current->fs->umask = 0022;
	}
	while (!kthread_should_stop()) {
		virtio_serial_poll();
		virtio_rpc_poll();
		if (evcore_shutdown_mode >= 0) {
			msleep(200);
			if (evcore_shutdown_mode == 2)
				kernel_restart(NULL);
			else if (evcore_shutdown_mode == 1)
				kernel_halt();
			else
				kernel_power_off();
		}
		usleep_range_state(500, 1500, TASK_INTERRUPTIBLE);
		if (kthread_should_stop())
			break;
	}
	return 0;
}


/* ---- real virtio-blk block device (blk-mq) ---- */

#define EVIO_BLK_MAX_SGL 32

#define EVIO_BLK_MAX_VOLS 8

struct evio_blk_dev;

/* One evio-blk volume: volume 0 is the default disk of the controller, volumes 1..N are
 * hot-added via evio-channel VOLUME_ADD/REMOVE (Phase G). Each volume owns its gendisk and
 * blk-mq tag set; requests carry the volume id in the virtio-blk request header `reserved`
 * field (virtio_blk_{read,write,flush}_vol_inst). */
struct evio_blk_vol {
	struct evio_blk_dev *dev;
	u32 id;
	bool read_only;
	struct blk_mq_tag_set tag_set;
	struct gendisk *disk;
};

struct evio_blk_dev {
	struct pci_dev *pdev;
	void __iomem *bar_va[EVCORE_BARS];
	int bars_requested;
	struct HalTable hal;
	struct evcore_hal_ctx hctx;
	struct evio_blk_vol *vols[EVIO_BLK_MAX_VOLS];
	int inst;
	int inited;
};

static struct evio_blk_dev *evio_blk_active;

static blk_status_t evio_blk_queue_rq(struct blk_mq_hw_ctx *hctx,
				   const struct blk_mq_queue_data *bd)
{
	struct request *rq = bd->rq;
	struct evio_blk_vol *v = hctx->queue->queuedata;
	struct evio_blk_dev *d = v ? v->dev : NULL;
	struct req_iterator iter;
	struct bio_vec bv;
	sector_t pos = blk_rq_pos(rq);
	u64 sector = (u64)pos << 9;
	blk_status_t st = BLK_STS_OK;
	int rc;

	if (!d || !v || !d->inited)
		return BLK_STS_IOERR;
	if (v->read_only && req_op(rq) == REQ_OP_WRITE) {
		blk_mq_end_request(rq, BLK_STS_IOERR);
		return BLK_STS_OK;
	}
	blk_mq_start_request(rq);
	switch (req_op(rq)) {
	case REQ_OP_READ:
	case REQ_OP_WRITE:
		rq_for_each_segment(bv, rq, iter) {
			void *buf = bvec_virt(&bv);
			if (req_op(rq) == REQ_OP_READ)
				rc = virtio_blk_read_vol_inst(d->inst, v->id, sector >> 9, buf, bv.bv_len);
			else
				rc = virtio_blk_write_vol_inst(d->inst, v->id, sector >> 9, buf, bv.bv_len);
			if (rc < 0) {
				pr_err("evio-blk: vol=%u op=%d sec=%llu len=%u rc=%d\n",
				       v->id, req_op(rq), (unsigned long long)(sector >> 9),
				       (unsigned)bv.bv_len, rc);
				st = BLK_STS_IOERR;
				break;
			}
			sector += bv.bv_len;
		}
		break;
	case REQ_OP_FLUSH:
		rc = virtio_blk_flush_vol_inst(d->inst, v->id);
		if (rc < 0)
			st = BLK_STS_IOERR;
		break;
	default:
		st = BLK_STS_NOTSUPP;
		break;
	}
	blk_mq_end_request(rq, st);
	return BLK_STS_OK;
}

static const struct blk_mq_ops evio_blk_mq_ops = {
	.queue_rq = evio_blk_queue_rq,
};

static const struct block_device_operations evio_blk_fops = {
	.owner = THIS_MODULE,
};

static int evio_blk_map_bars(struct evio_blk_dev *d, struct BarMap *bars)
{
	struct pci_dev *pdev = d->pdev;
	int i;

	memset(bars, 0, sizeof(*bars));
	d->bars_requested = pci_select_bars(pdev, IORESOURCE_MEM);
	if (d->bars_requested)
		pci_request_selected_regions(pdev, d->bars_requested, "evcore-blk");
	for (i = 0; i < EVCORE_BARS; i++) {
		resource_size_t start = pci_resource_start(pdev, i);
		resource_size_t len = pci_resource_len(pdev, i);
		int is64;

		if (!(pci_resource_flags(pdev, i) & IORESOURCE_MEM))
			continue;
		if (!start || !len)
			continue;
		d->bar_va[i] = pci_iomap(pdev, i, 0);
		if (!d->bar_va[i])
			return -ENOMEM;
		bars->bases[i] = (size_t)d->bar_va[i];
		is64 = (pci_resource_flags(pdev, i) & IORESOURCE_MEM_64) != 0;
		if (is64 && i + 1 < EVCORE_BARS) {
			bars->bases[i + 1] = bars->bases[i];
			i++;
		}
	}
	return 0;
}

static void evio_blk_unmap_bars(struct evio_blk_dev *d)
{
	int i;

	for (i = 0; i < EVCORE_BARS; i++) {
		if (!d->bar_va[i])
			continue;
		if (i > 0 && d->bar_va[i] == d->bar_va[i - 1])
			continue;
		pci_iounmap(d->pdev, d->bar_va[i]);
		d->bar_va[i] = NULL;
	}
	if (d->bars_requested)
		pci_release_selected_regions(d->pdev, d->bars_requested);
	d->bars_requested = 0;
}

/* Create one gendisk for evio volume `id` (0 = default, 1..N hot-added). */
static struct evio_blk_vol *evio_blk_vol_create(struct evio_blk_dev *d, u32 id,
						u64 sectors, bool read_only, u32 blk_size)
{
	struct evio_blk_vol *v;
	int rc;

	v = kzalloc(sizeof(*v), GFP_KERNEL);
	if (!v)
		return NULL;
	v->dev = d;
	v->id = id;
	v->read_only = read_only;
	memset(&v->tag_set, 0, sizeof(v->tag_set));
	v->tag_set.ops = &evio_blk_mq_ops;
	v->tag_set.nr_hw_queues = 1;
	v->tag_set.queue_depth = 16;
	v->tag_set.numa_node = NUMA_NO_NODE;
	v->tag_set.flags = BLK_MQ_F_BLOCKING;
	v->tag_set.driver_data = d;
	rc = blk_mq_alloc_tag_set(&v->tag_set);
	if (rc)
		goto err_free;
	v->disk = blk_mq_alloc_disk(&v->tag_set, NULL, v);
	if (IS_ERR(v->disk)) {
		v->disk = NULL;
		goto err_tag;
	}
	v->disk->major = 0;
	v->disk->first_minor = 0;
	v->disk->minors = 0;
	v->disk->fops = &evio_blk_fops;
	v->disk->private_data = v;
	if (id == 0)
		snprintf(v->disk->disk_name, DISK_NAME_LEN, "evio-blk%d", d->inst);
	else
		snprintf(v->disk->disk_name, DISK_NAME_LEN, "evio-blk%u", d->inst * 16 + id);
	if (blk_size >= 512) {
		struct queue_limits lim = queue_limits_start_update(v->disk->queue);
		lim.logical_block_size = blk_size;
		lim.physical_block_size = blk_size;
		if (blk_size > 512)
			lim.io_min = blk_size;
		rc = queue_limits_commit_update(v->disk->queue, &lim);
		if (rc)
			goto err_disk;
	}
	set_capacity(v->disk, sectors);
	if (read_only)
		set_disk_ro(v->disk, 1);
	rc = add_disk(v->disk);
	if (rc)
		goto err_disk;
	return v;
err_disk:
	put_disk(v->disk);
	v->disk = NULL;
err_tag:
	blk_mq_free_tag_set(&v->tag_set);
err_free:
	kfree(v);
	return NULL;
}

static void evio_blk_vol_destroy(struct evio_blk_vol *v)
{
	if (!v)
		return;
	if (v->disk) {
		del_gendisk(v->disk);
		put_disk(v->disk);
		v->disk = NULL;
	}
	blk_mq_free_tag_set(&v->tag_set);
	kfree(v);
}

/* Phase G: evio-channel control-plane callback for VOLUME_ADD / VOLUME_REMOVE. Adds or removes
 * an extra volume gendisk on the stable virtio-blk controller (id 0 = default disk). */
static int32_t evio_blk_ctrl_volume(uint32_t volume, uint64_t sectors, uint8_t read_only, uint8_t add)
{
	struct evio_blk_dev *d = evio_blk_active;
	struct evio_blk_vol *v;
	int i;

	if (!d || !d->inited)
		return -19;
	if (volume == 0 || volume >= EVIO_BLK_MAX_VOLS)
		return -22;
	if (add) {
		for (i = 0; i < EVIO_BLK_MAX_VOLS; i++)
			if (d->vols[i] && d->vols[i]->id == volume)
				return -17; /* EEXIST */
		if (sectors == 0)
			return -22;
		v = evio_blk_vol_create(d, volume, sectors, read_only != 0,
					virtio_blk_block_size_inst(d->inst));
		if (!v)
			return -12;
		d->vols[volume] = v;
		pr_info("evio-blk: VOLUME_ADD id=%u sectors=%llu ro=%u -> /dev/%s\n",
			volume, (unsigned long long)sectors, (unsigned)read_only,
			v->disk->disk_name);
		return 0;
	}
	v = d->vols[volume];
	if (!v)
		return -2; /* ENOENT */
	d->vols[volume] = NULL;
	pr_info("evio-blk: VOLUME_REMOVE id=%u (/dev/%s)\n", volume,
		v->disk ? v->disk->disk_name : "?");
	evio_blk_vol_destroy(v);
	return 0;
}

static int evio_blk_probe(struct pci_dev *pdev, const struct pci_device_id *id)
{
	struct evio_blk_dev *d;
	struct BarMap bars;
	u64 cap;
	u32 bs;
	int rc, inst;

	(void)id;
	d = kzalloc(sizeof(*d), GFP_KERNEL);
	if (!d)
		return -ENOMEM;
	d->pdev = pdev;
	d->hctx.pdev = pdev;
	d->inst = -1;
	rc = pci_enable_device(pdev);
	if (rc)
		goto err_free;
	pci_set_master(pdev);
	dma_set_mask(&pdev->dev, DMA_BIT_MASK(64));
	dma_set_coherent_mask(&pdev->dev, DMA_BIT_MASK(64));
	rc = evio_blk_map_bars(d, &bars);
	if (rc)
		goto err_disable;

	d->hal.ctx = &d->hctx;
	d->hal.mmio_read8 = ev_mmio_read8;
	d->hal.mmio_write8 = ev_mmio_write8;
	d->hal.mmio_read16 = ev_mmio_read16;
	d->hal.mmio_write16 = ev_mmio_write16;
	d->hal.mmio_read32 = ev_mmio_read32;
	d->hal.mmio_write32 = ev_mmio_write32;
	d->hal.pci_read_config = h_pci_read_config;
	d->hal.pci_write_config = h_pci_write_config;
	d->hal.dma_alloc = h_dma_alloc;
	d->hal.dma_free = h_dma_free;
	d->hal.dma_sync_for_device = h_dma_sync_for_device;
	d->hal.dma_sync_for_cpu = h_dma_sync_for_cpu;
	d->hal.now_us = h_now_us;
	d->hal.delay_us = h_delay_us;
	d->hal.page_size = h_page_size;
	d->hal.log = h_log;

	inst = virtio_blk_alloc_inst();
	if (inst < 0) {
		rc = -ENODEV;
		goto err_unmap;
	}
	d->inst = inst;
	rc = virtio_blk_init_pci_inst(inst, &d->hal, &bars);
	if (rc) {
		dev_err(&pdev->dev, "virtio_blk_init_pci_inst failed rc=%d\n", rc);
		virtio_blk_free_inst(inst);
		d->inst = -1;
		goto err_unmap;
	}
	cap = virtio_blk_capacity_inst(inst);
	bs = virtio_blk_block_size_inst(inst);
	if (!cap) {
		rc = -ENODEV;
		goto err_blk;
	}
	d->inited = 1;
	d->vols[0] = evio_blk_vol_create(d, 0, cap, false, bs);
	if (!d->vols[0]) {
		d->inited = 0;
		rc = -ENOMEM;
		goto err_blk;
	}
	evio_blk_active = d;
	dev_set_drvdata(&pdev->dev, d);
	dev_info(&pdev->dev, "virtio-blk /dev/%s cap=%llu bs=%u inst=%d\n",
		 d->vols[0]->disk->disk_name, (unsigned long long)cap, bs, inst);
	return 0;

err_blk:
	if (d->inst >= 0) {
		virtio_blk_shutdown_inst(d->inst);
		d->inst = -1;
	}
err_unmap:
	evio_blk_unmap_bars(d);
err_disable:
	pci_clear_master(pdev);
	pci_disable_device(pdev);
err_free:
	kfree(d);
	return rc;
}

static void evio_blk_remove(struct pci_dev *pdev)
{
	struct evio_blk_dev *d = dev_get_drvdata(&pdev->dev);
	int i;

	if (!d)
		return;
	d->inited = 0;
	if (evio_blk_active == d)
		evio_blk_active = NULL;
	for (i = 0; i < EVIO_BLK_MAX_VOLS; i++) {
		if (d->vols[i]) {
			evio_blk_vol_destroy(d->vols[i]);
			d->vols[i] = NULL;
		}
	}
	if (d->inst >= 0) {
		virtio_blk_shutdown_inst(d->inst);
		d->inst = -1;
	}
	evio_blk_unmap_bars(d);
	pci_clear_master(pdev);
	pci_disable_device(pdev);
	kfree(d);
}

/* ---- real virtio-net net_device ---- */

#define EVIO_NET_MAX_PORTS 8

struct evio_net_dev;

/* One evio-net port (Phase H): port 0 is the default NIC of the stable controller; ports
 * 1..N are hot-added through the evio-channel control plane (PORT_ADD/PORT_REMOVE). All ports
 * share the controller's single virtio-net instance; TX uses the shared transmit queue and the
 * RX poll thread demultiplexes frames to the port whose MAC matches the destination. */
struct evio_net_port {
	struct evio_net_dev *dev;
	struct net_device *ndev;
	u32 id;
	u8 mac[6];
	int opened;
};

struct evio_net_dev {
	struct pci_dev *pdev;
	void __iomem *bar_va[EVCORE_BARS];
	int bars_requested;
	struct HalTable hal;
	struct evcore_hal_ctx hctx;
	struct net_device *ndev;
	struct evio_net_port *ports[EVIO_NET_MAX_PORTS];
	int inst;
	int inited;
	int opened;
	struct task_struct *poll_thread;
	volatile int stop;
	spinlock_t lock;
};

static struct evio_net_dev *evio_net_active;

static int evio_net_open(struct net_device *ndev)
{
	struct evio_net_port *p = netdev_priv(ndev);

	p->opened = 1;
	if (p->dev)
		p->dev->opened = 1;
	netif_carrier_on(ndev);
	netif_start_queue(ndev);
	return 0;
}

static int evio_net_stop(struct net_device *ndev)
{
	struct evio_net_port *p = netdev_priv(ndev);

	p->opened = 0;
	netif_stop_queue(ndev);
	return 0;
}

static netdev_tx_t evio_net_start_xmit(struct sk_buff *skb, struct net_device *ndev)
{
	struct evio_net_port *p = netdev_priv(ndev);
	struct evio_net_dev *d = p ? p->dev : NULL;
	int len, rc;

	if (!d || !d->inited) {
		dev_kfree_skb(skb);
		return NETDEV_TX_OK;
	}
	len = skb->len;
	if (len < ETH_ZLEN) {
		if (skb_padto(skb, ETH_ZLEN) != 0) {
			dev_kfree_skb(skb);
			ndev->stats.tx_dropped++;
			return NETDEV_TX_OK;
		}
		len = ETH_ZLEN;
	}
	rc = virtio_net_tx_inst(d->inst, skb->data, len);
	if (rc < 0) {
		ndev->stats.tx_dropped++;
		dev_kfree_skb(skb);
		return NETDEV_TX_OK;
	}
	ndev->stats.tx_packets++;
	ndev->stats.tx_bytes += skb->len;
	dev_kfree_skb(skb);
	return NETDEV_TX_OK;
}

static void evio_net_set_rx_mode(struct net_device *dev) { (void)dev; }

static const struct net_device_ops evio_net_ops = {
	.ndo_open = evio_net_open,
	.ndo_stop = evio_net_stop,
	.ndo_start_xmit = evio_net_start_xmit,
	.ndo_set_rx_mode = evio_net_set_rx_mode,
};

static struct evio_net_port *evio_net_lookup_rx(struct evio_net_dev *d, const u8 *frame, int n)
{
	struct evio_net_port *fallback = d->ports[0];
	int i;

	if (n < 6)
		return fallback;
	for (i = 1; i < EVIO_NET_MAX_PORTS; i++) {
		struct evio_net_port *p = d->ports[i];
		if (p && memcmp(p->mac, frame, 6) == 0)
			return p;
	}
	return fallback;
}

static int evio_net_thread(void *arg)
{
	struct evio_net_dev *d = arg;
	u8 *buf;
	int n;

	buf = kmalloc(2048, GFP_KERNEL);
	if (!buf)
		return 0;
	while (!kthread_should_stop() && !d->stop) {
		for (;;) {
			struct evio_net_port *p;
			struct net_device *ndev;
			struct sk_buff *skb;

			n = virtio_net_rx_inst(d->inst, buf, 2048);
			if (n <= 0)
				break;
			p = evio_net_lookup_rx(d, buf, n);
			if (!p || !p->opened || !p->ndev)
				continue;
			ndev = p->ndev;
			skb = dev_alloc_skb(n + 2);
			if (!skb) {
				ndev->stats.rx_dropped++;
				continue;
			}
			skb_reserve(skb, 2);
			skb_put_data(skb, buf, n);
			skb->protocol = eth_type_trans(skb, ndev);
			skb->dev = ndev;
			ndev->stats.rx_packets++;
			ndev->stats.rx_bytes += n;
			netif_rx(skb);
		}
		schedule_timeout_interruptible(msecs_to_jiffies(2));
	}
	kfree(buf);
	return 0;
}

/* Phase H: evio-channel control-plane callback for PORT_ADD / PORT_REMOVE. Creates or removes
 * a net_device on the stable virtio-net controller (port 0 = default NIC). */
static int32_t evio_net_ctrl_port(uint32_t port, const uint8_t *mac, uint8_t add)
{
	struct evio_net_dev *d = evio_net_active;
	struct net_device *ndev;
	struct evio_net_port *p;
	int rc;

	if (!d || !d->inited)
		return -19;
	if (port == 0 || port >= EVIO_NET_MAX_PORTS)
		return -22;
	if (add) {
		if (!mac)
			return -22;
		if (d->ports[port])
			return -17;
		ndev = alloc_etherdev(sizeof(struct evio_net_port));
		if (!ndev)
			return -12;
		p = netdev_priv(ndev);
		memset(p, 0, sizeof(*p));
		p->dev = d;
		p->ndev = ndev;
		p->id = port;
		memcpy(p->mac, mac, 6);
		eth_hw_addr_set(ndev, mac);
		ndev->netdev_ops = &evio_net_ops;
		ndev->min_mtu = 68;
		ndev->max_mtu = 1500;
		snprintf(ndev->name, IFNAMSIZ, "evio-net%d", (int)port);
		SET_NETDEV_DEV(ndev, &d->pdev->dev);
		rc = register_netdev(ndev);
		if (rc) {
			free_netdev(ndev);
			return rc;
		}
		d->ports[port] = p;
		dev_info(&d->pdev->dev, "evio-net: PORT_ADD id=%u mac=%pM -> %s\n",
			 (unsigned)port, mac, ndev->name);
		return 0;
	}
	p = d->ports[port];
	if (!p)
		return -2;
	d->ports[port] = NULL;
	dev_info(&d->pdev->dev, "evio-net: PORT_REMOVE id=%u\n", (unsigned)port);
	if (p->ndev) {
		unregister_netdev(p->ndev);
		free_netdev(p->ndev);
	}
	return 0;
}

static int evio_net_probe(struct pci_dev *pdev, const struct pci_device_id *id)
{
	struct evio_net_dev *d;
	struct evio_net_port *p;
	struct net_device *ndev;
	struct BarMap bars;
	u8 mac[6];
	int rc, inst, i;

	(void)id;
	d = kzalloc(sizeof(*d), GFP_KERNEL);
	if (!d)
		return -ENOMEM;
	d->pdev = pdev;
	d->hctx.pdev = pdev;
	d->inst = -1;
	ndev = alloc_etherdev(sizeof(struct evio_net_port));
	if (!ndev) {
		kfree(d);
		return -ENOMEM;
	}
	p = netdev_priv(ndev);
	memset(p, 0, sizeof(*p));
	p->dev = d;
	p->ndev = ndev;
	p->id = 0;
	d->ndev = ndev;
	d->ports[0] = p;
	rc = pci_enable_device(pdev);
	if (rc)
		goto err_ndev;
	pci_set_master(pdev);
	dma_set_mask(&pdev->dev, DMA_BIT_MASK(64));
	dma_set_coherent_mask(&pdev->dev, DMA_BIT_MASK(64));
	d->bars_requested = pci_select_bars(pdev, IORESOURCE_MEM);
	if (d->bars_requested)
		pci_request_selected_regions(pdev, d->bars_requested, "evcore-net");
	memset(&bars, 0, sizeof(bars));
	for (i = 0; i < EVCORE_BARS; i++) {
		resource_size_t start = pci_resource_start(pdev, i);
		resource_size_t len = pci_resource_len(pdev, i);
		int is64;

		if (!(pci_resource_flags(pdev, i) & IORESOURCE_MEM))
			continue;
		if (!start || !len)
			continue;
		d->bar_va[i] = pci_iomap(pdev, i, 0);
		if (!d->bar_va[i]) {
			rc = -ENOMEM;
			goto err_unmap;
		}
		bars.bases[i] = (size_t)d->bar_va[i];
		is64 = (pci_resource_flags(pdev, i) & IORESOURCE_MEM_64) != 0;
		if (is64 && i + 1 < EVCORE_BARS) {
			bars.bases[i + 1] = bars.bases[i];
			i++;
		}
	}
	d->hal.ctx = &d->hctx;
	d->hal.mmio_read8 = ev_mmio_read8;
	d->hal.mmio_write8 = ev_mmio_write8;
	d->hal.mmio_read16 = ev_mmio_read16;
	d->hal.mmio_write16 = ev_mmio_write16;
	d->hal.mmio_read32 = ev_mmio_read32;
	d->hal.mmio_write32 = ev_mmio_write32;
	d->hal.pci_read_config = h_pci_read_config;
	d->hal.pci_write_config = h_pci_write_config;
	d->hal.dma_alloc = h_dma_alloc;
	d->hal.dma_free = h_dma_free;
	d->hal.dma_sync_for_device = h_dma_sync_for_device;
	d->hal.dma_sync_for_cpu = h_dma_sync_for_cpu;
	d->hal.now_us = h_now_us;
	d->hal.delay_us = h_delay_us;
	d->hal.page_size = h_page_size;
	d->hal.log = h_log;

	inst = virtio_net_alloc_inst();
	if (inst < 0) {
		rc = -ENODEV;
		goto err_unmap;
	}
	d->inst = inst;
	rc = virtio_net_init_pci_inst(inst, &d->hal, &bars);
	if (rc) {
		virtio_net_free_inst(inst);
		d->inst = -1;
		goto err_unmap;
	}
	if (virtio_net_mac_inst(inst, mac) == 0 && is_valid_ether_addr(mac))
		eth_hw_addr_set(ndev, mac);
	else {
		eth_hw_addr_random(ndev);
		memcpy(mac, ndev->dev_addr, 6);
	}
	memcpy(p->mac, mac, 6);
	ndev->netdev_ops = &evio_net_ops;
	ndev->min_mtu = 68;
	ndev->max_mtu = 1500;
	strscpy(ndev->name, "evio-net%d", IFNAMSIZ);
	SET_NETDEV_DEV(ndev, &pdev->dev);
	rc = register_netdev(ndev);
	if (rc)
		goto err_net;
	d->inited = 1;
	evio_net_active = d;
	dev_set_drvdata(&pdev->dev, d);
	d->stop = 0;
	d->poll_thread = kthread_create_on_node(evio_net_thread, d, NUMA_NO_NODE, "evio-net");
	if (!IS_ERR(d->poll_thread))
		wake_up_process(d->poll_thread);
	else
		d->poll_thread = NULL;
	dev_info(&pdev->dev, "virtio-net %s mac=%pM inst=%d\n", ndev->name, ndev->dev_addr, inst);
	return 0;

err_net:
	if (d->inst >= 0) {
		virtio_net_shutdown_inst(d->inst);
		d->inst = -1;
	}
err_unmap:
	for (i = 0; i < EVCORE_BARS; i++) {
		if (!d->bar_va[i])
			continue;
		if (i > 0 && d->bar_va[i] == d->bar_va[i - 1])
			continue;
		pci_iounmap(pdev, d->bar_va[i]);
	}
	if (d->bars_requested)
		pci_release_selected_regions(pdev, d->bars_requested);
	pci_clear_master(pdev);
	pci_disable_device(pdev);
err_ndev:
	free_netdev(ndev);
	kfree(d);
	return rc;
}

static void evio_net_remove(struct pci_dev *pdev)
{
	struct evio_net_dev *d = dev_get_drvdata(&pdev->dev);
	int i;

	if (!d)
		return;
	if (evio_net_active == d)
		evio_net_active = NULL;
	d->stop = 1;
	if (d->poll_thread) {
		kthread_stop(d->poll_thread);
		d->poll_thread = NULL;
	}
	for (i = 0; i < EVIO_NET_MAX_PORTS; i++) {
		struct evio_net_port *p = d->ports[i];
		if (!p)
			continue;
		d->ports[i] = NULL;
		if (p->ndev) {
			unregister_netdev(p->ndev);
			free_netdev(p->ndev);
		}
	}
	d->ndev = NULL;
	if (d->inst >= 0) {
		virtio_net_shutdown_inst(d->inst);
		d->inst = -1;
	}
	for (i = 0; i < EVCORE_BARS; i++) {
		if (!d->bar_va[i])
			continue;
		if (i > 0 && d->bar_va[i] == d->bar_va[i - 1])
			continue;
		pci_iounmap(pdev, d->bar_va[i]);
	}
	if (d->bars_requested)
		pci_release_selected_regions(pdev, d->bars_requested);
	pci_clear_master(pdev);
	pci_disable_device(pdev);
	kfree(d);
}


/* ---- evio-channel (1af4:106a) + evio-shmem (1af4:106b) ---- */

static int evio_map_bars(struct pci_dev *pdev, void __iomem *bar_va[EVCORE_BARS],
			 struct BarMap *bars)
{
	int i, bars_requested;

	memset(bars, 0, sizeof(*bars));
	bars_requested = pci_select_bars(pdev, IORESOURCE_MEM);
	if (bars_requested)
		pci_request_selected_regions(pdev, bars_requested, "evcore-evio");
	for (i = 0; i < EVCORE_BARS; i++) {
		resource_size_t start = pci_resource_start(pdev, i);
		resource_size_t len = pci_resource_len(pdev, i);
		int is64;

		if (!(pci_resource_flags(pdev, i) & IORESOURCE_MEM))
			continue;
		if (!start || !len)
			continue;
		bar_va[i] = pci_iomap(pdev, i, 0);
		if (!bar_va[i])
			return -ENOMEM;
		bars->bases[i] = (size_t)bar_va[i];
		is64 = (pci_resource_flags(pdev, i) & IORESOURCE_MEM_64) != 0;
		if (is64 && i + 1 < EVCORE_BARS) {
			bars->bases[i + 1] = bars->bases[i];
			bar_va[i + 1] = bar_va[i];
			i++;
		}
	}
	return bars_requested;
}

static void evio_unmap_bars(struct pci_dev *pdev, void __iomem *bar_va[EVCORE_BARS],
			    int bars_requested)
{
	int i;

	for (i = 0; i < EVCORE_BARS; i++) {
		if (!bar_va[i])
			continue;
		if (i > 0 && bar_va[i] == bar_va[i - 1])
			continue;
		pci_iounmap(pdev, bar_va[i]);
		bar_va[i] = NULL;
	}
	if (bars_requested)
		pci_release_selected_regions(pdev, bars_requested);
}

static void evcore_fill_hal(struct evcore_dev *sc)
{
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
	sc->hal.log = h_log;
	sc->hal.page_size = h_page_size;
}

static int evio_thread(void *arg)
{
	struct evcore_dev *sc = arg;

	while (!kthread_should_stop()) {
		evio_channel_poll();
		virtio_rpc_poll_evio();
		if (evcore_shutdown_mode >= 0) {
			msleep(200);
			if (evcore_shutdown_mode == 2)
				kernel_restart(NULL);
			else if (evcore_shutdown_mode == 1)
				kernel_halt();
			else
				kernel_power_off();
		}
		usleep_range_state(500, 1500, TASK_INTERRUPTIBLE);
	}
	return 0;
}

static int evio_probe(struct pci_dev *pdev, const struct pci_device_id *id)
{
	struct evcore_dev *sc;
	struct BarMap bars;
	void __iomem *bar_va[EVCORE_BARS];
	int i, rc, bars_requested;

	(void)id;
	if (pdev->vendor != 0x1af4 || pdev->device != 0x106a)
		return -ENODEV;
	sc = kzalloc(sizeof(*sc), GFP_KERNEL);
	if (!sc)
		return -ENOMEM;
	sc->pdev = pdev;
	mutex_init(&sc->lock);

	rc = pci_enable_device(pdev);
	if (rc) {
		dev_err(&pdev->dev, "evio: pci_enable_device: %d\n", rc);
		goto err_free;
	}
	pci_set_master(pdev);
	dma_set_mask(&pdev->dev, DMA_BIT_MASK(64));
	dma_set_coherent_mask(&pdev->dev, DMA_BIT_MASK(64));
	memset(bar_va, 0, sizeof(bar_va));
	bars_requested = evio_map_bars(pdev, bar_va, &bars);
	if (bars_requested < 0) {
		rc = bars_requested;
		goto err_unmap;
	}
	for (i = 0; i < EVCORE_BARS; i++)
		sc->bar_va[i] = bar_va[i];
	sc->bars_requested = bars_requested;
	evcore_fill_hal(sc);

	rc = evio_channel_init_pci(&sc->hal, &bars);
	if (rc != 0) {
		dev_err(&pdev->dev, "evio_channel_init_pci failed rc=%d\n", rc);
		goto err_unmap;
	}
	evio_channel_connect(1);
	for (i = 0; i < 2000; i++) {
		evio_channel_poll();
		if (evio_channel_state() == 2)
			break;
		msleep(1);
	}
	if (evio_channel_state() != 2) {
		dev_err(&pdev->dev, "evio-channel did not connect (state=%d)\n",
			evio_channel_state());
		goto err_unmap;
	}
	rc = virtio_rpc_init(&evcore_ops, (const uint8_t *)"linux",
			     (const uint8_t *)"fileos-linux-1");
	if (rc != 0) {
		dev_err(&pdev->dev, "virtio_rpc_init failed rc=%d\n", rc);
		goto err_unmap;
	}
	{
		int32_t crc = evio_ctrl_init(NULL, NULL);
		evio_ctrl_set_hotplug(evio_blk_ctrl_volume, evio_net_ctrl_port);
		dev_info(&pdev->dev, "evio-ctrl: init=%d negotiated=%d caps=%x\n",
		    (int)crc, (int)evio_ctrl_negotiated(), (unsigned)evio_ctrl_caps());
	}
	sc->running = 1;
	sc->thread = kthread_create_on_node(evio_thread, sc, NUMA_NO_NODE, "evcore-evio");
	if (IS_ERR(sc->thread)) {
		rc = PTR_ERR(sc->thread);
		dev_err(&pdev->dev, "evio kthread_create failed %d\n", rc);
		goto err_unmap;
	}
	wake_up_process(sc->thread);
	dev_set_drvdata(&pdev->dev, sc);
	dev_info(&pdev->dev, "EVRP server running on evio-channel (1af4:106a)\n");
	return 0;

err_unmap:
	evio_unmap_bars(pdev, bar_va, bars_requested < 0 ? 0 : bars_requested);
	pci_clear_master(pdev);
	pci_disable_device(pdev);
err_free:
	kfree(sc);
	return rc ? rc : -ENODEV;
}

static void evio_remove(struct pci_dev *pdev)
{
	struct evcore_dev *sc = dev_get_drvdata(&pdev->dev);

	if (!sc)
		return;
	if (sc->thread) {
		kthread_stop(sc->thread);
		sc->thread = NULL;
	}
	evio_channel_shutdown();
	evio_unmap_bars(pdev, sc->bar_va, sc->bars_requested);
	pci_clear_master(pdev);
	pci_disable_device(pdev);
	kfree(sc);
}

static int evshm_probe(struct pci_dev *pdev, const struct pci_device_id *id)
{
	struct evcore_dev *sc;
	struct BarMap bars;
	void __iomem *bar_va[EVCORE_BARS];
	int i, rc, bars_requested;
	uint64_t base, size;
	int32_t nrc;

	(void)id;
	if (pdev->vendor != 0x1af4 || pdev->device != 0x106b)
		return -ENODEV;
	sc = kzalloc(sizeof(*sc), GFP_KERNEL);
	if (!sc)
		return -ENOMEM;
	sc->pdev = pdev;
	mutex_init(&sc->lock);

	rc = pci_enable_device(pdev);
	if (rc) {
		dev_err(&pdev->dev, "evshm: pci_enable_device: %d\n", rc);
		goto err_free;
	}
	pci_set_master(pdev);
	dma_set_mask(&pdev->dev, DMA_BIT_MASK(64));
	dma_set_coherent_mask(&pdev->dev, DMA_BIT_MASK(64));
	memset(bar_va, 0, sizeof(bar_va));
	bars_requested = evio_map_bars(pdev, bar_va, &bars);
	if (bars_requested < 0) {
		rc = bars_requested;
		goto err_unmap;
	}
	for (i = 0; i < EVCORE_BARS; i++)
		sc->bar_va[i] = bar_va[i];
	sc->bars_requested = bars_requested;
	evcore_fill_hal(sc);

	rc = evio_shmem_init_pci(&sc->hal, &bars);
	if (rc != 0) {
		dev_err(&pdev->dev, "evio_shmem_init_pci failed rc=%d\n", rc);
		goto err_unmap;
	}
	base = evio_shmem_base();
	size = evio_shmem_size();
	nrc = evio_shmem_notify(0, 24);
	dev_info(&pdev->dev, "evio-shmem base=%llx size=%llu notify=%d -> %s\n",
		 (unsigned long long)base, (unsigned long long)size, nrc,
		 (base && size && nrc == 0) ? "EVIO_SHMEM_TEST PASS" : "EVIO_SHMEM_TEST FAIL");
	/* Map the shared window through the page tables and attach the v1 header. */
	if (base && size >= 4096) {
		uint8_t *wb = (uint8_t *)ioremap((phys_addr_t)base, (size_t)size);
		if (wb) {
			int32_t wrc = evio_shmem_win_init(wb, (size_t)size, 256, 0, 0);
			dev_info(&pdev->dev, "evio-shmem win: map=%p init=%d\n", wb, (int)wrc);
			iounmap(wb);
		}
	}
	dev_set_drvdata(&pdev->dev, sc);
	return 0;

err_unmap:
	evio_unmap_bars(pdev, bar_va, bars_requested < 0 ? 0 : bars_requested);
	pci_clear_master(pdev);
	pci_disable_device(pdev);
err_free:
	kfree(sc);
	return rc ? rc : -ENODEV;
}

static void evshm_remove(struct pci_dev *pdev)
{
	struct evcore_dev *sc = dev_get_drvdata(&pdev->dev);

	if (!sc)
		return;
	evio_shmem_shutdown();
	evio_unmap_bars(pdev, sc->bar_va, sc->bars_requested);
	pci_clear_master(pdev);
	pci_disable_device(pdev);
	kfree(sc);
}

/* ---- real virtio-gpu framebuffer + dirty-band flush (Phase I) ---- */

static u64 evio_gpu_band_hash(const u8 *p, size_t n)
{
	u64 h = 1469598103934665603ULL;
	size_t i;

	for (i = 0; i + 8 <= n; i += 8) {
		u64 v;

		memcpy(&v, p + i, 8);
		h = (h ^ v) * 1099511628211ULL;
	}
	for (; i < n; i++)
		h = (h ^ p[i]) * 1099511628211ULL;
	return h;
}

static u32 evio_gpu_flush_dirty(struct evio_gpu_dev *g)
{
	u8 *fb;
	u32 b, dirty = 0;

	if (!g->running || !g->band_hash || !g->band_dirty)
		return 0;
	fb = virtio_gpu_framebuffer();
	if (!fb)
		return 0;
	for (b = 0; b < g->band_count; b++) {
		u32 y0 = b * EVIO_GPU_BAND_H;
		u32 y1 = y0 + EVIO_GPU_BAND_H;
		u64 h;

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
	if (!dirty)
		return 0;
	mutex_lock(&g->lock);
	for (b = 0; b < g->band_count; ) {
		u32 b0, y0, y1;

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
	mutex_unlock(&g->lock);
	g->flushes++;
	g->dirty_bands += dirty;
	return dirty;
}

static int evio_gpu_thread(void *arg)
{
	struct evio_gpu_dev *g = arg;

	msleep(20);
	while (!kthread_should_stop() && !g->stop) {
		evio_gpu_flush_dirty(g);
		msleep(16);
	}
	return 0;
}

static int evio_gpu_probe(struct pci_dev *pdev, const struct pci_device_id *id)
{
	struct evio_gpu_dev *g;
	struct BarMap bars;
	void __iomem *bar_va[EVCORE_BARS];
	u32 x = 0, y = 0, w = 0, h = 0;
	int i, rc, bars_requested;

	(void)id;
	if (pdev->vendor != 0x1af4 || pdev->device != 0x1050)
		return -ENODEV;
	g = kzalloc(sizeof(*g), GFP_KERNEL);
	if (!g)
		return -ENOMEM;
	mutex_init(&g->lock);
	rc = pci_enable_device(pdev);
	if (rc) {
		dev_err(&pdev->dev, "evio-gpu: pci_enable_device: %d\n", rc);
		goto err_free;
	}
	pci_set_master(pdev);
	dma_set_mask(&pdev->dev, DMA_BIT_MASK(64));
	dma_set_coherent_mask(&pdev->dev, DMA_BIT_MASK(64));
	memset(bar_va, 0, sizeof(bar_va));
	bars_requested = evio_map_bars(pdev, bar_va, &bars);
	if (bars_requested < 0) {
		rc = bars_requested;
		goto err_unmap;
	}
	for (i = 0; i < EVCORE_BARS; i++)
		g->bar_va[i] = bar_va[i];
	g->bars_requested = bars_requested;
	g->base.pdev = pdev;
	for (i = 0; i < EVCORE_BARS; i++)
		g->base.bar_va[i] = bar_va[i];
	g->base.bars_requested = bars_requested;
	evcore_fill_hal(&g->base);
	g->hal = g->base.hal;
	rc = virtio_gpu_init_pci(&g->hal, &bars);
	if (rc != 0) {
		dev_err(&pdev->dev, "virtio_gpu_init_pci failed rc=%d\n", rc);
		goto err_unmap;
	}
	(void)virtio_gpu_display_info(&x, &y, &w, &h);
	if (!w || !h) {
		w = 1024;
		h = 768;
	}
	rc = virtio_gpu_framebuffer_init(w, h);
	if (rc != 0) {
		dev_err(&pdev->dev, "virtio_gpu_framebuffer_init %ux%u failed rc=%d\n",
			w, h, rc);
		virtio_gpu_shutdown();
		goto err_unmap;
	}
	g->width = virtio_gpu_width();
	g->height = virtio_gpu_height();
	g->stride = virtio_gpu_stride();
	if (!g->width || !g->height || !g->stride) {
		virtio_gpu_shutdown();
		rc = -ENODEV;
		goto err_unmap;
	}
	g->band_count = (g->height + EVIO_GPU_BAND_H - 1) / EVIO_GPU_BAND_H;
	g->band_hash = kzalloc(g->band_count * sizeof(u64), GFP_KERNEL);
	g->band_dirty = kzalloc(g->band_count, GFP_KERNEL);
	if (!g->band_hash || !g->band_dirty) {
		rc = -ENOMEM;
		goto err_fb;
	}
	virtio_gpu_clear(0x20, 0x30, 0x40, 0xff);
	g->running = 1;
	g->thread = kthread_create_on_node(evio_gpu_thread, g, NUMA_NO_NODE,
					   "evcore-gpu");
	if (IS_ERR(g->thread)) {
		rc = PTR_ERR(g->thread);
		g->running = 0;
		goto err_fb;
	}
	wake_up_process(g->thread);
	dev_set_drvdata(&pdev->dev, g);
	dev_info(&pdev->dev,
		 "evio-gpu: framebuffer %ux%u stride=%u bands=%u\n",
		 g->width, g->height, g->stride, g->band_count);
	return 0;

err_fb:
	kfree(g->band_hash);
	kfree(g->band_dirty);
	virtio_gpu_shutdown();
err_unmap:
	evio_unmap_bars(pdev, bar_va, bars_requested < 0 ? 0 : bars_requested);
	pci_clear_master(pdev);
	pci_disable_device(pdev);
err_free:
	kfree(g);
	return rc ? rc : -ENODEV;
}

static void evio_gpu_remove(struct pci_dev *pdev)
{
	struct evio_gpu_dev *g = dev_get_drvdata(&pdev->dev);

	if (!g)
		return;
	if (g->thread) {
		g->stop = 1;
		kthread_stop(g->thread);
		g->thread = NULL;
	}
	g->running = 0;
	virtio_gpu_shutdown();
	dev_info(&pdev->dev, "evio-gpu: stopped flushes=%u dirty_bands=%u\n",
		 g->flushes, g->dirty_bands);
	kfree(g->band_hash);
	kfree(g->band_dirty);
	evio_unmap_bars(pdev, g->bar_va, g->bars_requested);
	pci_clear_master(pdev);
	pci_disable_device(pdev);
	kfree(g);
}

/* ---- PCI driver ---- */

static int evcore_probe(struct pci_dev *pdev, const struct pci_device_id *id)
{
	struct evcore_dev *sc;
	struct BarMap bars;
	int i, rc, err;

	(void)id;
	if (pdev->vendor != 0x1af4 || pdev->device != 0x1043)
		return -ENODEV;
	sc = kzalloc(sizeof(*sc), GFP_KERNEL);
	if (!sc)
		return -ENOMEM;
	sc->pdev = pdev;
	mutex_init(&sc->lock);

	err = pci_enable_device(pdev);
	if (err) {
		dev_err(&pdev->dev, "pci_enable_device: %d\n", err);
		goto err_free;
	}
	pci_set_master(pdev);
	dma_set_mask(&pdev->dev, DMA_BIT_MASK(64));
	dma_set_coherent_mask(&pdev->dev, DMA_BIT_MASK(64));
	sc->bars_requested = pci_select_bars(pdev, IORESOURCE_MEM);
	if (sc->bars_requested)
		pci_request_selected_regions(pdev, sc->bars_requested, "evcore");

	for (i = 0; i < EVCORE_BARS; i++) {
		resource_size_t start = pci_resource_start(pdev, i);
		resource_size_t len = pci_resource_len(pdev, i);
		int is64;

		if (!(pci_resource_flags(pdev, i) & IORESOURCE_MEM))
			continue;
		if (!start || !len)
			continue;
		sc->bar_va[i] = pci_iomap(pdev, i, 0);
		if (!sc->bar_va[i]) {
			dev_err(&pdev->dev, "cannot map BAR%d\n", i);
			goto err_unmap;
		}
		is64 = (pci_resource_flags(pdev, i) & IORESOURCE_MEM_64) != 0;
		if (is64 && i + 1 < EVCORE_BARS) {
			sc->bar_va[i + 1] = sc->bar_va[i];
			i++;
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

	rc = virtio_serial_init_pci(&sc->hal, &bars);
	if (rc != 0) {
		dev_err(&pdev->dev, "virtio_serial_init_pci failed rc=%d\n", rc);
		goto err_unmap;
	}
	dev_info(&pdev->dev, "virtio-serial core initialised\n");

	for (i = 0; i < 2000; i++) {
		virtio_serial_poll();
		sc->port = virtio_serial_port();
		if (sc->port > 0)
			break;
		msleep(1);
	}
	dev_info(&pdev->dev, "port=%d\n", sc->port);
	if (sc->port <= 0) {
		dev_err(&pdev->dev, "no named port opened\n");
		goto err_unmap;
	}
	rc = virtio_rpc_init(&evcore_ops, (const uint8_t *)"linux",
			     (const uint8_t *)"fileos-linux-1");
	if (rc != 0) {
		dev_err(&pdev->dev, "virtio_rpc_init failed rc=%d\n", rc);
		goto err_unmap;
	}
	sc->running = 1;
	sc->thread = kthread_create_on_node(evcore_thread, sc, NUMA_NO_NODE, "evcore");
	if (IS_ERR(sc->thread)) {
		rc = PTR_ERR(sc->thread);
		dev_err(&pdev->dev, "kthread_create failed %d\n", rc);
		goto err_unmap;
	}
	wake_up_process(sc->thread);
	dev_set_drvdata(&pdev->dev, sc);
	evcore_dev = sc;
	dev_info(&pdev->dev, "RPC server running on virtio-serial port %d\n", sc->port);
	return 0;

err_unmap:
	for (i = 0; i < EVCORE_BARS; i++) {
		if (!sc->bar_va[i])
			continue;
		if (i > 0 && sc->bar_va[i] == sc->bar_va[i - 1])
			continue;
		pci_iounmap(pdev, sc->bar_va[i]);
	}
	if (sc->bars_requested)
		pci_release_selected_regions(pdev, sc->bars_requested);
	pci_clear_master(pdev);
	pci_disable_device(pdev);
err_free:
	kfree(sc);
	return rc ? rc : -ENODEV;
}

static void evcore_remove(struct pci_dev *pdev)
{
	struct evcore_dev *sc = dev_get_drvdata(&pdev->dev);
	int i;

	if (!sc)
		return;
	if (sc->thread) {
		kthread_stop(sc->thread);
		sc->thread = NULL;
	}
	if (sc->port > 0)
		virtio_serial_shutdown();
	for (i = 0; i < EVCORE_BARS; i++) {
		if (!sc->bar_va[i])
			continue;
		if (i > 0 && sc->bar_va[i] == sc->bar_va[i - 1])
			continue;
		pci_iounmap(pdev, sc->bar_va[i]);
	}
	if (sc->bars_requested)
		pci_release_selected_regions(pdev, sc->bars_requested);
	pci_clear_master(pdev);
	pci_disable_device(pdev);
	if (evcore_dev == sc)
		evcore_dev = NULL;
	kfree(sc);
}

static const struct pci_device_id evcore_pci_ids[] = {
	{ PCI_DEVICE(0x1af4, 0x1043) },
	{ 0 }
};
MODULE_DEVICE_TABLE(pci, evcore_pci_ids);

static struct pci_driver evcore_pci_driver = {
	.name = "evcore",
	.id_table = evcore_pci_ids,
	.probe = evcore_probe,
	.remove = evcore_remove,
	.driver_managed_dma = true,
};

static const struct pci_device_id evio_blk_pci_ids[] = {
	{ PCI_DEVICE(0x1af4, 0x1042) },
	{ 0 }
};
MODULE_DEVICE_TABLE(pci, evio_blk_pci_ids);

static struct pci_driver evio_blk_pci_driver = {
	.name = "evcore-blk",
	.id_table = evio_blk_pci_ids,
	.probe = evio_blk_probe,
	.remove = evio_blk_remove,
	.driver_managed_dma = true,
};

static const struct pci_device_id evio_net_pci_ids[] = {
	{ PCI_DEVICE(0x1af4, 0x1041) },
	{ 0 }
};
MODULE_DEVICE_TABLE(pci, evio_net_pci_ids);

static struct pci_driver evio_net_pci_driver = {
	.name = "evcore-net",
	.id_table = evio_net_pci_ids,
	.probe = evio_net_probe,
	.remove = evio_net_remove,
	.driver_managed_dma = true,
};

static const struct pci_device_id evio_gpu_pci_ids[] = {
	{ PCI_DEVICE(0x1af4, 0x1050) },
	{ 0 }
};
MODULE_DEVICE_TABLE(pci, evio_gpu_pci_ids);

static struct pci_driver evio_gpu_pci_driver = {
	.name = "evcore-gpu",
	.id_table = evio_gpu_pci_ids,
	.probe = evio_gpu_probe,
	.remove = evio_gpu_remove,
	.driver_managed_dma = true,
};

static const struct pci_device_id evio_pci_ids[] = {
	{ PCI_DEVICE(0x1af4, 0x106a) },
	{ 0 }
};
MODULE_DEVICE_TABLE(pci, evio_pci_ids);

static struct pci_driver evio_pci_driver = {
	.name = "evcore-evio",
	.id_table = evio_pci_ids,
	.probe = evio_probe,
	.remove = evio_remove,
	.driver_managed_dma = true,
};

static const struct pci_device_id evshm_pci_ids[] = {
	{ PCI_DEVICE(0x1af4, 0x106b) },
	{ 0 }
};
MODULE_DEVICE_TABLE(pci, evshm_pci_ids);

static struct pci_driver evshm_pci_driver = {
	.name = "evcore-evio-shmem",
	.id_table = evshm_pci_ids,
	.probe = evshm_probe,
	.remove = evshm_remove,
	.driver_managed_dma = true,
};

static void evcore_release_inbox(u16 did)
{
	struct pci_dev *pdev;

	pdev = pci_get_device(0x1af4, did, NULL);
	while (pdev) {
		if (pdev->dev.driver)
			device_release_driver(&pdev->dev);
		pci_dev_put(pdev);
		pdev = pci_get_device(0x1af4, did, pdev);
	}
}

static int __init evcore_init(void)
{
	int rc;

	/* The in-tree virtio_pci driver binds these functions at boot; release them first so
	 * our drivers can claim the devices.  Order matters: serial, then blk, then net. */
	evcore_release_inbox(0x1043);
	rc = pci_register_driver(&evcore_pci_driver);
	if (rc)
		return rc;
	evcore_release_inbox(0x1042);
	rc = pci_register_driver(&evio_blk_pci_driver);
	if (rc)
		pr_warn("evcore: evcore-blk registration failed %d\n", rc);
	evcore_release_inbox(0x1041);
	rc = pci_register_driver(&evio_net_pci_driver);
	if (rc)
		pr_warn("evcore: evcore-net registration failed %d\n", rc);
	evcore_release_inbox(0x1050);
	rc = pci_register_driver(&evio_gpu_pci_driver);
	if (rc)
		pr_warn("evcore: evcore-gpu registration failed %d\n", rc);
	evcore_release_inbox(0x106a);
	rc = pci_register_driver(&evio_pci_driver);
	if (rc)
		pr_warn("evcore: evcore-evio registration failed %d\n", rc);
	evcore_release_inbox(0x106b);
	rc = pci_register_driver(&evshm_pci_driver);
	if (rc)
		pr_warn("evcore: evcore-evio-shmem registration failed %d\n", rc);
	return 0;
}

static void __exit evcore_exit(void)
{
	pci_unregister_driver(&evshm_pci_driver);
	pci_unregister_driver(&evio_pci_driver);
	pci_unregister_driver(&evio_gpu_pci_driver);
	pci_unregister_driver(&evio_net_pci_driver);
	pci_unregister_driver(&evio_blk_pci_driver);
	pci_unregister_driver(&evcore_pci_driver);
}

module_init(evcore_init);
module_exit(evcore_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("easy-vm-virtio evcore EVRP driver (virtio-serial)");
