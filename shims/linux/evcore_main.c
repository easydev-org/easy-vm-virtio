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
#include <linux/hw_random.h>
#include <linux/mm.h>
#include <linux/input.h>
#include <linux/input-event-codes.h>
#include <linux/fb.h>
#include <linux/miscdevice.h>
#include <linux/uaccess.h>
#if defined(CONFIG_SND) && IS_ENABLED(CONFIG_SND_PCM)
#include <sound/core.h>
#include <sound/pcm.h>
#include <sound/pcm_params.h>
#endif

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
	/* evio extension: fixed refresh rate in fps (0 = default 250 fps / 4 ms flush period). */
	uint32_t fps;
	struct fb_info *fb_info;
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

/* evio extensions: host-tunable sound quality and input report rate (EVRP SND_PARAMS/INPUT_RATE). */
static u32 evio_snd_rate_req;   /* Hz; 0 = unrestricted */
static u32 evio_snd_bits_req;   /* bits per sample; 0 = unrestricted */
static u32 evio_snd_ch_req;     /* channels; 0 = unrestricted */
static u32 evio_input_rate_hz;  /* Hz; 0 = default (10 ms poll / IRQ-driven) */

static struct evcore_dev *evcore_dev;
static void evio_vport_init_devs(void);
static void evio_vport_remove_devs(void);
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

static struct evio_gpu_dev *evio_gpu_global;

static int32_t ops_set_display(void *ctx, u32 width, u32 height)
{
	int rc;

	(void)ctx;
	if (width == 0 || height == 0 || width > 4096 || height > 4096)
		return -22;
	if (!evio_gpu_global) {
		if (virtio_gpu_resize(width, height) == 0)
			return 0;
		return -19;
	}
	rc = virtio_gpu_resize(width, height);
	if (rc == 0) {
		evio_gpu_global->width = virtio_gpu_width();
		evio_gpu_global->height = virtio_gpu_height();
		evio_gpu_global->stride = virtio_gpu_stride();
		evio_gpu_global->band_count =
			(evio_gpu_global->height + EVIO_GPU_BAND_H - 1) / EVIO_GPU_BAND_H;
	}
	return rc;
}

/* evio extensions: fixed GPU refresh rate (fps; 0 = default 250 fps). */
static int32_t ops_gpu_fps(void *ctx, u32 fps)
{
	(void)ctx;
	if (fps > 1000)
		return -22;
	if (evio_gpu_global)
		evio_gpu_global->fps = fps;
	return 0;
}

/* evio extensions: hot-plug / unplug a virtual display (scanout 1..=3). */
static int32_t ops_display_add(void *ctx, u32 scanout, u32 width, u32 height)
{
	int rc;

	(void)ctx;
	if (scanout == 0 || scanout > 3 || width == 0 || height == 0 ||
	    width > 4096 || height > 4096)
		return -22;
	rc = virtio_gpu_display_add(scanout, width, height);
	if (rc == 0 && evio_gpu_global)
		pr_info("evio-gpu: display scanout=%u %ux%u hot-plugged\n",
			scanout, width, height);
	return rc;
}

static int32_t ops_display_remove(void *ctx, u32 scanout)
{
	int rc;

	(void)ctx;
	if (scanout == 0 || scanout > 3)
		return -22;
	rc = virtio_gpu_display_remove(scanout);
	if (rc == 0 && evio_gpu_global)
		pr_info("evio-gpu: display scanout=%u unplugged\n", scanout);
	return rc;
}

/* evio extensions: sound quality (rate Hz, bits per sample, channels; 0 = unrestricted). */
static int32_t ops_snd_params(void *ctx, u32 rate_hz, u32 bits, u32 channels)
{
	static const u32 rate_tbl[13] = {5512, 8000, 11025, 16000, 22050, 32000, 44100,
					 48000, 64000, 88200, 96000, 176400, 192000};
	int i, ok = 0;

	(void)ctx;
	if (rate_hz) {
		for (i = 0; i < 13; i++)
			if (rate_tbl[i] == rate_hz)
				ok = 1;
		if (!ok)
			return -22;
	}
	if (bits && bits != 8 && bits != 16 && bits != 24 && bits != 32)
		return -22;
	if (channels && (channels < 1 || channels > 8))
		return -22;
	evio_snd_rate_req = rate_hz;
	evio_snd_bits_req = bits;
	evio_snd_ch_req = channels;
	pr_info("evio-snd: params rate=%u bits=%u channels=%u\n",
		rate_hz, bits, channels);
	return 0;
}

/* evio extensions: input report rate in Hz (0 = default 10 ms poll / IRQ driven). */
static int32_t ops_input_rate(void *ctx, u32 hz)
{
	(void)ctx;
	if (hz > 10000)
		return -22;
	evio_input_rate_hz = hz;
	pr_info("evio-input: report rate %u Hz\n", hz);
	return 0;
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
	.set_display = ops_set_display,
	.gpu_fps = ops_gpu_fps,
	.display_add = ops_display_add,
	.display_remove = ops_display_remove,
	.snd_params = ops_snd_params,
	.input_rate = ops_input_rate,
};

/* ---- worker thread ---- */

/* kthreads inherit kthreadd's fs (usually NULL): adopt the filesystem
 * context that PID 1 left behind.  Linux 7.3.9 moved this to
 * userspace_init_fs (init_task.fs stays init_fs, which is the pre-pivot
 * rootfs); older kernels keep it in init_task.fs.
 * Both the virtio-serial worker and the evio-channel worker serve EVRP, so
 * both must call this: without it the evio-channel thread's root is the
 * empty pre-pivot rootfs and every FS_* RPC returns ENOENT. */
static void evcore_adopt_init_fs(void)
{
	extern struct task_struct init_task;
	extern struct fs_struct *userspace_init_fs;
	struct fs_struct *init_fs_ctx = userspace_init_fs;
	struct path root, pwd;

	if (!init_fs_ctx)
		init_fs_ctx = init_task.fs;
	if (!init_fs_ctx || !current->fs)
		return;
	read_seqlock_excl(&init_fs_ctx->seq);
	root = init_fs_ctx->root;
	pwd = init_fs_ctx->pwd;
	path_get(&root);
	path_get(&pwd);
	read_sequnlock_excl(&init_fs_ctx->seq);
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

static int evcore_thread(void *arg)
{
	struct evcore_dev *sc = arg;

	evcore_adopt_init_fs();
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

struct evio_blk_dev;

struct evio_blk_dev;

/* One in-flight async SG request: the whole bio submitted as one indirect table. */
struct evio_blk_req {
	struct list_head node;
	struct request *rq;
	u64 token;
	int nseg;
	bool write;
	dma_addr_t dma_addrs[64];
	u32 lens[64];
	u64 submit_ns;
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
	spinlock_t lock;
	struct list_head inflight;
	struct evio_blk_req *by_tok[64]; /* token low bits -> req lookup (avoid list scan) */
	atomic_t inflight_count;
	atomic_t irq_seen;
	wait_queue_head_t done_wq;
	struct task_struct *complete_thread;
	bool stop_thread;
	int irq;
	bool irq_registered;
	u64 stat_n, stat_irq, stat_submit, stat_busy;
	int stat_max_inflight, stat_max_batch, stat_sub_max;
	u64 stat_lat_sum, stat_lat_max, stat_qrq, stat_saw, stat_sub_ns;
};


static struct evio_blk_dev *evio_blk_active;

/* Completion IRQ: the backend raises an interrupt when it posts used-ring entries.
 * Only wake the completion thread here (the IRQ may be shared). */
static int evio_blk_reap(struct evio_blk_dev *d);

static irqreturn_t evio_blk_irq(int irq, void *data)
{
	struct evio_blk_dev *d = data;

	(void)irq;
	atomic_inc(&d->irq_seen);
	d->stat_irq++;
	/* Threaded IRQ: the hardirq handler only wakes the per-vector IRQ thread, which
	 * reaps completions and calls blk_mq_end_request. This is the same model native
	 * virtio_blk uses (request_threaded_irq) and avoids our own wakeup thread. */
	return IRQ_WAKE_THREAD;
}

static irqreturn_t evio_blk_irq_thread(int irq, void *data)
{
	struct evio_blk_dev *d = data;

	(void)irq;
	while (evio_blk_reap(d) > 0)
		;
	return IRQ_HANDLED;
}

/* Reap all finished SG requests and complete the corresponding block requests. */
static int evio_blk_reap(struct evio_blk_dev *d)
{
	u64 toks[64];
	u8 sts[64];
	int nb, total = 0;

	for (;;) {
		unsigned long flags;

		spin_lock_irqsave(&d->lock, flags);
		nb = virtio_blk_poll_sg_vol_batch_inst(d->inst, toks, sts, 64);
		spin_unlock_irqrestore(&d->lock, flags);
		if (nb <= 0)
			break;
		total += nb;
		if (nb > d->stat_max_batch) d->stat_max_batch = nb;
		{
			int inf = atomic_read(&d->inflight_count);
			if (inf > d->stat_max_inflight) d->stat_max_inflight = inf;
			d->stat_n += nb;
			if ((d->stat_n % 8192) < (u64)nb)
				pr_info("evio-blk: stat n=%llu irq=%llu maxinf=%d maxbatch=%d submax=%d busy=%llu lat_avg=%lluns lat_max=%lluns submit_avg=%lluns\n",
					d->stat_n, d->stat_irq, d->stat_max_inflight, d->stat_max_batch,
					d->stat_sub_max, d->stat_busy,
					d->stat_lat_sum / d->stat_n, d->stat_lat_max,
					d->stat_sub_ns / d->stat_n);
		}
		for (int b = 0; b < nb; b++) {
			struct evio_blk_req *r, *tmp, *found = NULL;
			u64 tok = toks[b];
			u8 st = sts[b];

			spin_lock_irqsave(&d->lock, flags);
			r = d->by_tok[tok & 63];
			if (r && r->token == tok) {
				found = r;
				d->by_tok[tok & 63] = NULL;
				list_del(&found->node);
			}
			if (found) {
				spin_unlock_irqrestore(&d->lock, flags);
				atomic_dec(&d->inflight_count);
				if (found->submit_ns) {
					u64 dt = ktime_get_ns() - found->submit_ns;
					d->stat_lat_sum += dt;
					if (dt > d->stat_lat_max) d->stat_lat_max = dt;
				}
				for (int i = 0; i < found->nseg; i++)
					dma_unmap_page(&d->pdev->dev, found->dma_addrs[i],
						       found->lens[i],
						       found->write ? DMA_TO_DEVICE : DMA_FROM_DEVICE);
				blk_mq_end_request(found->rq, st == 0 ? BLK_STS_OK : BLK_STS_IOERR);
				kfree(found);
			} else {
				spin_unlock_irqrestore(&d->lock, flags);
			}
		}
	}
	return total;
}

/* Completion thread: sleeps until the completion IRQ (or a safety timeout), then reaps. */
static int evio_blk_complete_thread(void *arg)
{
	struct evio_blk_dev *d = arg;

	while (!kthread_should_stop() && !READ_ONCE(d->stop_thread)) {
		int seen = atomic_read(&d->irq_seen);

		/* The wait condition MUST turn true on the event (IRQ sequence bump) — otherwise
		 * wait_event_interruptible_timeout always sleeps the full timeout. */
		wait_event_interruptible_timeout(d->done_wq,
			atomic_read(&d->irq_seen) != seen ||
			kthread_should_stop() || READ_ONCE(d->stop_thread),
			msecs_to_jiffies(2));
		while (evio_blk_reap(d) > 0)
			;
	}
	return 0;
}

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
	d->stat_qrq++;
	{
		int inf = atomic_read(&d->inflight_count);
		if (inf > d->stat_saw) d->stat_saw = inf;
	}
	/* NOTE: do NOT reap completions here. Calling blk_mq_end_request() from inside
	 * queue_rq() makes blk-mq treat the queue as synchronous and dispatch only one
	 * request at a time (measured max in-flight 2 with 8 threads). Completions are
	 * reaped solely by the completion thread woken by the MSI-X IRQ. */
	if (v->read_only && req_op(rq) == REQ_OP_WRITE) {
		blk_mq_end_request(rq, BLK_STS_IOERR);
		return BLK_STS_OK;
	}
	blk_mq_start_request(rq);
	switch (req_op(rq)) {
	case REQ_OP_READ:
	case REQ_OP_WRITE: {
		struct evio_blk_req *r;
		bool is_write = req_op(rq) == REQ_OP_WRITE;
		u64 addrs[64];
		u32 lens[64];
		int nseg = 0;
		u64 tok;
		unsigned long flags;

		r = kzalloc(sizeof(*r), GFP_ATOMIC);
		if (!r) {
			blk_mq_end_request(rq, BLK_STS_RESOURCE);
			return BLK_STS_OK;
		}
		INIT_LIST_HEAD(&r->node);
		r->rq = rq;
		r->write = is_write;
		rq_for_each_segment(bv, rq, iter) {
			if (nseg >= 64) {
				st = BLK_STS_NOTSUPP;
				break;
			}
			r->dma_addrs[nseg] = dma_map_page(&d->pdev->dev, bv.bv_page,
							  bv.bv_offset, bv.bv_len,
							  is_write ? DMA_TO_DEVICE : DMA_FROM_DEVICE);
			if (dma_mapping_error(&d->pdev->dev, r->dma_addrs[nseg])) {
				st = BLK_STS_RESOURCE;
				break;
			}
			r->lens[nseg] = bv.bv_len;
			addrs[nseg] = (u64)r->dma_addrs[nseg];
			lens[nseg] = bv.bv_len;
			nseg++;
		}
		if (st != BLK_STS_OK || nseg == 0) {
			for (int i = 0; i < nseg; i++)
				dma_unmap_page(&d->pdev->dev, r->dma_addrs[i], r->lens[i],
					       is_write ? DMA_TO_DEVICE : DMA_FROM_DEVICE);
			kfree(r);
			blk_mq_end_request(rq, st != BLK_STS_OK ? st : BLK_STS_IOERR);
			return BLK_STS_OK;
		}
		r->nseg = nseg;
		r->submit_ns = ktime_get_ns();
		spin_lock_irqsave(&d->lock, flags);
		tok = virtio_blk_submit_sg_vol_async_inst(d->inst, is_write ? 1 : 0, v->id,
							  sector >> 9, addrs, lens, nseg);
		if ((s64)tok >= 0) {
			r->token = tok;
			list_add_tail(&r->node, &d->inflight);
			d->by_tok[tok & 63] = r;
			{
				int inf = atomic_inc_return(&d->inflight_count);
				d->stat_submit++;
				if (inf > d->stat_sub_max) d->stat_sub_max = inf;
			}
			spin_unlock_irqrestore(&d->lock, flags);
			{
				u64 dt = ktime_get_ns() - r->submit_ns;
				d->stat_sub_ns += dt;
			}
			return BLK_STS_OK;
		}
		spin_unlock_irqrestore(&d->lock, flags);
		for (int i = 0; i < nseg; i++)
			dma_unmap_page(&d->pdev->dev, r->dma_addrs[i], r->lens[i],
				       is_write ? DMA_TO_DEVICE : DMA_FROM_DEVICE);
		kfree(r);
		if ((s64)tok == -16) {
			d->stat_busy++;
			blk_mq_end_request(rq, BLK_STS_RESOURCE);
		} else
			blk_mq_end_request(rq, BLK_STS_IOERR);
		return BLK_STS_OK;
	}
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
	v->tag_set.queue_depth = 64;
	v->tag_set.numa_node = NUMA_NO_NODE;
	v->tag_set.flags = 0; /* queue_rq is non-blocking async */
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

	(void)virtio_blk_bench(&d->hal, &bars);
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
	spin_lock_init(&d->lock);
	INIT_LIST_HEAD(&d->inflight);
	atomic_set(&d->inflight_count, 0);
	atomic_set(&d->irq_seen, 0);
	init_waitqueue_head(&d->done_wq);
	d->stat_n = 0; d->stat_irq = 0; d->stat_max_inflight = 0; d->stat_max_batch = 0;
	d->stat_submit = 0; d->stat_busy = 0; d->stat_sub_max = 0;
	d->stat_lat_sum = 0; d->stat_lat_max = 0;
	d->stat_qrq = 0; d->stat_saw = 0; d->stat_sub_ns = 0;
	d->irq = pci_alloc_irq_vectors(pdev, 2, 2, PCI_IRQ_MSIX | PCI_IRQ_MSI);
	if (d->irq > 0) {
		if (d->irq > 1) {
			int v = pci_irq_vector(pdev, 1);
			int irc = request_threaded_irq(v, evio_blk_irq, evio_blk_irq_thread, IRQF_SHARED, "evio-blk", d);
			if (irc == 0) {
				d->irq_registered = true;
				pr_info("evio-blk: irq vector=%d registered\n", v);
			} else {
				pr_warn("evio-blk: request_irq(vec=%d) failed rc=%d, polling completion\n", v, irc);
			}
		}
	} else {
		pr_warn("evio-blk: no irq vectors rc=%d\n", d->irq);
	}
	d->complete_thread = kthread_run(evio_blk_complete_thread, d, "evio-blk-complete");
	if (IS_ERR(d->complete_thread))
		d->complete_thread = NULL;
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
	WRITE_ONCE(d->stop_thread, true);
	if (d->complete_thread) {
		kthread_stop(d->complete_thread);
		d->complete_thread = NULL;
	}
	for (;;) {
		evio_blk_reap(d);
		if (atomic_read(&d->inflight_count) == 0)
			break;
		msleep(1);
	}
	if (d->irq_registered) {
		free_irq(d->irq, d);
		d->irq_registered = false;
	}
	if (d->irq > 0)
		pci_free_irq_vectors(pdev);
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
	/* Async TX: post the frame without waiting for its completion. The guest's TX queue then
	 * holds up to TX_POOL frames in flight (like qemu's virtio-net tx queue); completions are
	 * reaped later from the NAPI-like tx_poll path. Previously evio_net_start_xmit called the
	 * synchronous tx_inst (notify + spin until reaped), so every packet paid a full round trip
	 * and throughput collapsed to ~10k pps vs 90k+ for the native driver. */
	rc = virtio_net_tx_post_inst(d->inst, skb->data, len);
	if (rc == -16) {
		/* TX pool full: stop the queue and tell the stack to requeue this skb (do NOT free
		 * it). The poll thread calls netif_wake_queue once completions free slots. */
		netif_stop_queue(ndev);
		return NETDEV_TX_BUSY;
	}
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
		/* Reap completed TX descriptors (the xmit path is async) and restart the queue if
		 * it was stopped because the TX pool was full. */
		{
			int inflight = virtio_net_tx_poll_inst(d->inst);

			if (inflight >= 0) {
				struct evio_net_port *tp;

				for (int pi = 0; pi < EVIO_NET_MAX_PORTS; pi++) {
					tp = d->ports[pi];
					if (tp && tp->ndev && tp->opened &&
					    netif_queue_stopped(tp->ndev) && inflight < 8)
						netif_wake_queue(tp->ndev);
				}
			}
		}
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

	(void)virtio_net_bench(&d->hal, &bars);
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

	evcore_adopt_init_fs();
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

/* Flush every hot-plugged extra display (scanout 1..=3): the whole surface is transferred and
 * flushed when its framebuffer is present. */
static void evio_gpu_flush_extra(struct evio_gpu_dev *g)
{
	u32 sid;

	(void)g;
	for (sid = 1; sid <= 3; sid++) {
		u32 w = 0, h = 0, stride = 0;
		u8 *fb = virtio_gpu_display_fb(sid, &w, &h, &stride);

		if (fb && w && h)
			(void)virtio_gpu_display_flush(sid, 0, 0, w, h);
	}
}

static int evio_gpu_thread(void *arg)
{
	struct evio_gpu_dev *g = arg;
	unsigned int period_ms = 4;

	if (g->fps) {
		period_ms = 1000 / g->fps;
		if (period_ms < 1)
			period_ms = 1;
	}
	msleep(period_ms);
	while (!kthread_should_stop() && !g->stop) {
		evio_gpu_flush_dirty(g);
		evio_gpu_flush_extra(g);
		if (g->fps) {
			period_ms = 1000 / g->fps;
			if (period_ms < 1)
				period_ms = 1;
		} else {
			period_ms = 4;
		}
		msleep(period_ms);
	}
	return 0;
}

#if IS_ENABLED(CONFIG_FB) && IS_ENABLED(CONFIG_FB_DEVICE)
/* fbdev front-end for the evio-gpu framebuffer so /dev/fb0 + mmap works exactly like the
 * native virtio_gpu DRM fbdev. The pixels live in the virtio-gpu DMA framebuffer returned by
 * virtio_gpu_framebuffer(); evio_gpu_thread watches dirty bands and flushes them to the host. */
static int evio_fb_mmap(struct fb_info *info, struct vm_area_struct *vma)
{
	unsigned long len = vma->vm_end - vma->vm_start;
	unsigned long size = (unsigned long)info->screen_size;

	if (len > size)
		return -EINVAL;
	return remap_pfn_range(vma, vma->vm_start,
			       virt_to_phys((void *)info->screen_buffer) >> PAGE_SHIFT,
			       len, vma->vm_page_prot);
}

static const struct fb_ops evio_fb_ops = {
	.owner = THIS_MODULE,
	.fb_fillrect = sys_fillrect,
	.fb_copyarea = sys_copyarea,
	.fb_imageblit = sys_imageblit,
	.fb_mmap = evio_fb_mmap,
};

static int evio_gpu_fbdev_init(struct evio_gpu_dev *g, struct device *dev)
{
	struct fb_info *info;
	u8 *fb = virtio_gpu_framebuffer();
	int rc;

	if (!fb || !g->width || !g->height || !g->stride)
		return -ENODEV;
	info = framebuffer_alloc(0, dev);
	if (!info)
		return -ENOMEM;
	strscpy(info->fix.id, "eviogpufb", sizeof(info->fix.id));
	info->fix.smem_start = virt_to_phys(fb);
	info->fix.smem_len = g->stride * g->height;
	info->fix.type = FB_TYPE_PACKED_PIXELS;
	info->fix.visual = FB_VISUAL_TRUECOLOR;
	info->fix.line_length = g->stride;
	info->fix.accel = FB_ACCEL_NONE;
	info->var.xres = g->width;
	info->var.yres = g->height;
	info->var.xres_virtual = g->width;
	info->var.yres_virtual = g->height;
	info->var.bits_per_pixel = 32;
	info->var.red.offset = 16; info->var.red.length = 8;
	info->var.green.offset = 8; info->var.green.length = 8;
	info->var.blue.offset = 0; info->var.blue.length = 8;
	info->var.transp.offset = 24; info->var.transp.length = 8;
	info->screen_buffer = fb;
	info->screen_size = info->fix.smem_len;
	info->fbops = &evio_fb_ops;
	info->flags = FBINFO_VIRTFB;
	info->par = g;
	rc = fb_alloc_cmap(&info->cmap, 256, 0);
	if (rc) {
		framebuffer_release(info);
		return rc;
	}
	rc = register_framebuffer(info);
	if (rc) {
		fb_dealloc_cmap(&info->cmap);
		framebuffer_release(info);
		return rc;
	}
	g->fb_info = info;
	return 0;
}

static void evio_gpu_fbdev_fini(struct evio_gpu_dev *g)
{
	if (!g->fb_info)
		return;
	unregister_framebuffer(g->fb_info);
	fb_dealloc_cmap(&g->fb_info->cmap);
	framebuffer_release(g->fb_info);
	g->fb_info = NULL;
}
#else
static int evio_gpu_fbdev_init(struct evio_gpu_dev *g, struct device *dev) { return 0; }
static void evio_gpu_fbdev_fini(struct evio_gpu_dev *g) {}
#endif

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
	(void)virtio_gpu_bench(&g->hal, &bars);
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
	evio_gpu_global = g;
	rc = evio_gpu_fbdev_init(g, &pdev->dev);
	if (rc)
		dev_warn(&pdev->dev, "evio-gpu: fbdev registration failed rc=%d\n", rc);
	else
		dev_info(&pdev->dev, "evio-gpu: /dev/fb0 registered\n");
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
	if (evio_gpu_global == g)
		evio_gpu_global = NULL;
	evio_gpu_fbdev_fini(g);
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
	evio_vport_init_devs();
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
	evio_vport_remove_devs();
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


/* ---- /dev/vport0pN: expose the virtio-serial ports of the evcore (1af4:1043) device ----
 * The native virtio_console driver names its char devices /dev/vport<device>p<port>; evio keeps
 * that convention (device 0 = the evcore serial function) so userspace can read/write the ports
 * exactly like the native driver's nodes. Data path = virtio_serial_{read,write}_port(). */
#define EVIO_VPORT_MAX 4
struct evio_vport {
	struct miscdevice misc;
	u32 port;
	/* Coalescing buffer for writable ports: small guest writes are accumulated and posted in
	 * up to 4 KiB chunks (each chunk = 1 virtqueue notify to the host). Without this every
	 * 64-byte write costs a notify + completion-ISR round trip (~135 KB/s on a serial port
	 * where the host sleeps between chunks). */
	u8 *pend;
	size_t pend_len;
	struct delayed_work flush_work;
	struct workqueue_struct *flush_wq;
};
static struct evio_vport evio_vport_devs[EVIO_VPORT_MAX];
static int evio_vport_registered[EVIO_VPORT_MAX];
static void evio_vport_init_devs(void);
static void evio_vport_remove_devs(void);

static ssize_t evio_vport_read(struct file *filp, char __user *ubuf, size_t count, loff_t *ppos)
{
	struct evio_vport *v = container_of(filp->private_data, struct evio_vport, misc);
	u32 port = v->port;
	u8 *kbuf;
	int n, tries;

	if (!count || count > 4096)
		count = count ? 4096 : 1;
	kbuf = kmalloc(count, GFP_KERNEL);
	if (!kbuf)
		return -ENOMEM;
	for (tries = 0; tries < 2000; tries++) {
		virtio_serial_poll_port(port);
		n = virtio_serial_read_port(port, kbuf, count);
		if (n > 0) {
			if (copy_to_user(ubuf, kbuf, (size_t)n)) {
				kfree(kbuf);
				return -EFAULT;
			}
			kfree(kbuf);
			*ppos += n;
			return n;
		}
		if (filp->f_flags & O_NONBLOCK) {
			kfree(kbuf);
			return -EAGAIN;
		}
		usleep_range_state(500, 1000, TASK_INTERRUPTIBLE);
		if (signal_pending(current)) {
			kfree(kbuf);
			return -ERESTARTSYS;
		}
	}
	kfree(kbuf);
	return 0;
}

/* Push one chunk (<= 4096 bytes) to the port: post into the TX slot ring, kick once, poll for the
 * completion. Returns the bytes accepted or a negative errno. */
static ssize_t evio_vport_push(u32 port, const u8 *kbuf, size_t count)
{
	int n, tries;
	size_t done = 0;

	if (!count)
		return 0;
	if (count > 4096)
		count = 4096;
	/* Post as many chunks as the TX slot ring accepts (up to 8) BEFORE polling for
	 * completions: the core now has TX_SLOTS buffers per port and notifies the host on each
	 * write, so the host can drain a whole burst in one notify pass. Polling only when the
	 * ring is full (or after all data was posted) turns the old write->wait->write loop into
	 * a pipelined burst. */
	while (done < count) {
		int posted = 0;
		int kicked = 0;

		for (tries = 0; tries < 2000; tries++) {
			if (done >= count || posted >= 8)
				break;
			n = virtio_serial_write_port_nokick(port, kbuf + done, count - done);
			if (n > 0) {
				done += (size_t)n;
				posted++;
				continue;
			}
			if (n == -4) { /* all TX slots busy: kick the batch, poll and retry */
				if (posted > 0 && !kicked) { virtio_serial_kick_port(port); kicked = 1; }
				virtio_serial_poll_port(port);
				if (posted > 0)
					break;
				udelay(20);
				if (signal_pending(current)) {
					kfree(kbuf);
					return done ? (ssize_t)done : -ERESTARTSYS;
				}
				continue;
			}
			kfree(kbuf);
			return done ? (ssize_t)done : n;
		}
		if (tries == 2000) {
			kfree(kbuf);
			return done ? (ssize_t)done : -EAGAIN;
		}
		if (!kicked) virtio_serial_kick_port(port);
		virtio_serial_poll_port(port);
	}
	return done;
}

static void evio_vport_flush_work(struct work_struct *work)
{
	struct evio_vport *v = container_of(to_delayed_work(work), struct evio_vport, flush_work);
	if (v->pend && v->pend_len) {
		(void)evio_vport_push(v->port, v->pend, v->pend_len);
		v->pend_len = 0;
	}
}

static ssize_t evio_vport_write(struct file *filp, const char __user *ubuf, size_t count, loff_t *ppos)
{
	struct evio_vport *v = container_of(filp->private_data, struct evio_vport, misc);
	u32 port = v->port;
	size_t off = 0;

	if (!count)
		return 0;
	if (!v->pend) {
		v->pend = kmalloc(4096, GFP_KERNEL);
		if (!v->pend)
			return -ENOMEM;
		v->pend_len = 0;
	}
	/* Copy into the coalescing buffer; flush a full 4 KiB chunk (or on fsync/close). */
	while (off < count) {
		size_t room = 4096 - v->pend_len;
		size_t take = count - off < room ? count - off : room;
		if (copy_from_user(v->pend + v->pend_len, ubuf + off, take))
			return off ? (ssize_t)off : -EFAULT;
		v->pend_len += take;
		off += take;
		if (v->pend_len == 4096) {
			ssize_t r = evio_vport_push(port, v->pend, v->pend_len);
			if (r < 0) return r;
			v->pend_len = 0;
		}
	}
	/* Deferred flush: small writes are coalesced in the 4 KiB buffer but must still reach
	 * the host after a short idle (10 ms), not only on close or when 4 KiB accumulates. */
	if (v->pend_len && v->flush_wq)
		queue_delayed_work(v->flush_wq, &v->flush_work, msecs_to_jiffies(10));
	*ppos += off;
	return (ssize_t)off;
}

static int evio_vport_release(struct inode *inode, struct file *filp)
{
	struct evio_vport *v = container_of(filp->private_data, struct evio_vport, misc);
	if (v->flush_wq)
		cancel_delayed_work_sync(&v->flush_work);
	if (v->pend && v->pend_len) {
		(void)evio_vport_push(v->port, v->pend, v->pend_len);
		v->pend_len = 0;
	}
	if (v->pend) {
		kfree(v->pend);
		v->pend = NULL;
	}
	return 0;
}

static int evio_vport_open(struct inode *inode, struct file *filp)
{
	struct evio_vport *v = container_of(filp->private_data, struct evio_vport, misc);
	u32 port = v->port;

	virtio_serial_poll_port(port);
	if (!virtio_serial_port_open(port))
		return -ENODEV;
	return 0;
}

static const struct file_operations evio_vport_fops = {
	.owner = THIS_MODULE,
	.open = evio_vport_open,
	.release = evio_vport_release,
	.read = evio_vport_read,
	.write = evio_vport_write,
};

static void evio_vport_init_devs(void)
{
	static const char *names[EVIO_VPORT_MAX] = {
		"vport0p0", "vport0p1", "vport0p2", "vport0p3",
	};
	int i;

	for (i = 0; i < EVIO_VPORT_MAX; i++) {
		if (evio_vport_registered[i])
			continue;
		evio_vport_devs[i].port = (u32)i;
		if (!evio_vport_devs[i].flush_wq) {
			evio_vport_devs[i].flush_wq = alloc_ordered_workqueue("evport-flush", 0);
			INIT_DELAYED_WORK(&evio_vport_devs[i].flush_work, evio_vport_flush_work);
		}
		evio_vport_devs[i].misc.minor = MISC_DYNAMIC_MINOR;
		evio_vport_devs[i].misc.name = names[i];
		evio_vport_devs[i].misc.fops = &evio_vport_fops;
		if (misc_register(&evio_vport_devs[i].misc) == 0)
			evio_vport_registered[i] = 1;
	}
}

static void evio_vport_remove_devs(void)
{
	int i;

	for (i = 0; i < EVIO_VPORT_MAX; i++) {
		if (evio_vport_registered[i]) {
			misc_deregister(&evio_vport_devs[i].misc);
			evio_vport_registered[i] = 0;
		}
	}
}

/* ---- auxiliary virtio devices: rng (hwrng), input (evdev), balloon, gpu, snd ---- */

struct evaux_dev {
	struct pci_dev *pdev;
	void __iomem *bar_va[EVCORE_BARS];
	int bars_requested;
	struct HalTable hal;
	struct evcore_hal_ctx hctx;
	u16 did;
	struct hwrng rng;
	int rng_registered;
	struct input_dev *input;
	/* Own virtio-input core instance (keyboard and tablet are two separate devices; the
	 * core's legacy single-instance ABI keeps one DEFAULT_INST, so both shim devices using it
	 * drained/acked the same queue — the second device's init overwrote DEFAULT_INST and the
	 * first device's events were lost). */
	int32_t input_inst;
	struct task_struct *input_thread;
	volatile int input_stop;
	int input_opened;
	wait_queue_head_t input_wq;
	int input_irq;
	bool input_irq_registered;
	volatile int input_irq_seen;
	volatile int input_irq_pending;
	/* Native virtio-balloon: a kthread follows config num_pages and
	 * inflates/deflates pages allocated from the kernel page allocator. */
#define EVBALLOON_MAX_PAGES 8192
	struct page *balloon_pages[EVBALLOON_MAX_PAGES];
	int balloon_npages;
	struct task_struct *balloon_thread;
	volatile int balloon_stop;
#if defined(CONFIG_SND) && IS_ENABLED(CONFIG_SND_PCM)
	struct snd_card *snd_card;
	struct snd_pcm *snd_pcm;
	struct snd_pcm_substream *snd_sub;
	struct task_struct *snd_thread;
	volatile int snd_stop;
	volatile int snd_running;
	u32 snd_stream_id;
	u8 snd_fmt;
	u8 snd_rate;
	u8 snd_channels;
	u32 snd_buffer_bytes;
	u32 snd_period_bytes;
	u64 snd_period_ns;
	u32 snd_frame_bytes;
	unsigned int snd_hw_ptr;
	struct BarMap snd_bars;
#endif
};

static int evaux_map_bars(struct evaux_dev *d, struct BarMap *bars)
{
	struct pci_dev *pdev = d->pdev;
	int i;

	memset(bars, 0, sizeof(*bars));
	d->bars_requested = pci_select_bars(pdev, IORESOURCE_MEM);
	if (d->bars_requested)
		pci_request_selected_regions(pdev, d->bars_requested, "evcore-aux");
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

static void evaux_unmap_bars(struct evaux_dev *d)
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

static void evaux_hal_init(struct evaux_dev *d)
{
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
}

static int evaux_rng_read(struct hwrng *rng, void *data, size_t max, bool wait)
{
	int rc;

	(void)wait;
	rc = virtio_rng_read_inst(0, (uint8_t *)data, max);
	if (rc < 0)
		return 0;
	return rc;
}

/* MSI-X/INTx handler: wake the input thread (all real work happens in the thread; events are
 * delivered to evdev from process context). Draining from hardirq/threaded-IRQ context was
 * tried and dropped events (the kthread is the proven path); the kthread polls the queue and
 * drains immediately when woken. */
static irqreturn_t evaux_input_irq(int irq, void *data)
{
	struct evaux_dev *d = data;

	(void)irq;
	d->input_irq_seen++;
	d->input_irq_pending = 1;
	wake_up_interruptible(&d->input_wq);
	return IRQ_HANDLED;
}

static void evaux_input_drain(struct evaux_dev *d)
{
	uint8_t ev[8];

	for (;;) {
		int rc = virtio_input_read_inst(d->input_inst, ev);
		u16 ty, code;
		u32 val;

		if (rc != 1)
			break;
		ty = ev[0] | (ev[1] << 8);
		code = ev[2] | (ev[3] << 8);
		val = ev[4] | (ev[5] << 8) | (ev[6] << 16) | (ev[7] << 24);
		input_event(d->input, ty, code, (int)val);
		if (ty == 0x00 && code == 0x00)
			input_sync(d->input);
	}
	(void)virtio_input_ack_irq_inst(d->input_inst);
}

static int evaux_input_thread(void *arg)
{
	struct evaux_dev *d = arg;

	while (!d->input_stop) {
		evaux_input_drain(d);
		if (!d->input_irq_registered) {
			u32 hz = evio_input_rate_hz;
			unsigned int us = hz ? 1000000 / hz : 200;

			if (us < 100)
				us = 100;
			usleep_range_state(us, us + 100, TASK_INTERRUPTIBLE);
			continue;
		}
		/* Sleep until an IRQ or the 10ms safety timeout; drain first at loop top. */
		{
			unsigned int to_ms = evio_input_rate_hz ?
				(1000 / evio_input_rate_hz ? 1000 / evio_input_rate_hz : 1) : 10;

			wait_event_interruptible_timeout(d->input_wq,
				d->input_stop || d->input_irq_pending,
				msecs_to_jiffies(to_ms));
		}
		d->input_irq_pending = 0;
	}
	return 0;
}

static int evaux_balloon_thread(void *arg)
{
	struct evaux_dev *d = arg;

	while (!d->balloon_stop) {
		uint32_t target;

		/* Refresh num_pages / actual from the device config space. */
		(void)virtio_balloon_config_actual();
		target = virtio_balloon_num_pages();
		/* Loop until the core's own count (d->actual tracked by inflate/deflate)
		 * reaches the target. NOTE: virtio_balloon_actual() reads the core state
		 * that our own inflate() updates, so it works as the loop guard. */
		/* Batch inflation/deflation: the core supports up to MAX_PFNS=256 PFNs per
		 * queue request, so do not pay one notify + spin + config write per page. */
		{
			u32 pfns[256];
			int have = 0;

			while (virtio_balloon_actual() < target &&
			       d->balloon_npages < EVBALLOON_MAX_PAGES && have < 256) {
				struct page *pg = alloc_page(GFP_KERNEL | __GFP_ZERO);

				if (!pg)
					break;
				pfns[have++] = (u32)page_to_pfn(pg);
				d->balloon_pages[d->balloon_npages++] = pg;
			}
			if (have > 0) {
				int r = virtio_balloon_inflate(pfns, have);
				if (r < have) {
					/* Roll back pages not accepted by the core. */
					while (have > (r > 0 ? r : 0)) {
						have--;
						d->balloon_npages--;
						__free_page(d->balloon_pages[d->balloon_npages]);
					}
				}
			}
		}
		{
			u32 pfns[256];
			int have = 0;

			while (virtio_balloon_actual() > target && d->balloon_npages > 0 && have < 256) {
				struct page *pg = d->balloon_pages[d->balloon_npages - 1];

				pfns[have++] = (u32)page_to_pfn(pg);
				d->balloon_npages--;
			}
			if (have > 0) {
				int r = virtio_balloon_deflate(pfns, have);
				int accepted = r > 0 ? r : 0;
				/* Free pages: accepted ones were returned to the host; pages the host
				 * rejected stay ballooned (put back). */
				for (int i = 0; i < have; i++) {
					if (i < accepted)
						__free_page(pfn_to_page(pfns[i]));
					else
						d->balloon_pages[d->balloon_npages++] = pfn_to_page(pfns[i]);
				}
			}
		}
		/* Keep the device config `actual` in sync with the core state. */
		if (virtio_balloon_actual() == 0 && d->balloon_npages == 0)
			(void)virtio_balloon_config_actual();
		msleep(10);
	}
	return 0;
}

#if defined(CONFIG_SND) && IS_ENABLED(CONFIG_SND_PCM)
static u8 evsnd_virtio_format(snd_pcm_format_t f)
{
	switch (f) {
	case SNDRV_PCM_FORMAT_U8: return 4;
	case SNDRV_PCM_FORMAT_S16_LE: return 5;
	case SNDRV_PCM_FORMAT_S24_3LE: return 11;
	case SNDRV_PCM_FORMAT_S32_LE: return 17;
	case SNDRV_PCM_FORMAT_FLOAT_LE: return 19;
	default: return 0xff;
	}
}

static u8 evsnd_virtio_rate(unsigned int rate)
{
	switch (rate) {
	case 5512: return 0;
	case 8000: return 1;
	case 11025: return 2;
	case 16000: return 3;
	case 22050: return 4;
	case 32000: return 5;
	case 44100: return 6;
	case 48000: return 7;
	case 64000: return 8;
	case 88200: return 9;
	case 96000: return 10;
	case 176400: return 11;
	case 192000: return 12;
	default: return 0xff;
	}
}

static int evsnd_open(struct snd_pcm_substream *substream)
{
	struct evaux_dev *d = snd_pcm_substream_chip(substream);
	struct snd_pcm_runtime *runtime = substream->runtime;
	uint8_t dir = 0;
	uint32_t feats = 0, chmin = 0, chmax = 0;
	uint64_t formats = 0, rates = 0;
	u64 fmtbits = 0;
	unsigned int ratebits = 0;
	int i;

	(void)d;
	if (virtio_snd_pcm_info_inst(0, d->snd_stream_id, &dir, &feats, &formats, &rates,
				(uint8_t *)&chmin, (uint8_t *)&chmax) != 0)
		return -ENODEV;
	if (formats & (1ULL << 4))
		fmtbits |= SNDRV_PCM_FMTBIT_U8;
	if (formats & (1ULL << 5))
		fmtbits |= SNDRV_PCM_FMTBIT_S16_LE;
	if (formats & (1ULL << 11))
		fmtbits |= SNDRV_PCM_FMTBIT_S24_3LE;
	if (formats & (1ULL << 17))
		fmtbits |= SNDRV_PCM_FMTBIT_S32_LE;
	if (formats & (1ULL << 19))
		fmtbits |= SNDRV_PCM_FMTBIT_FLOAT_LE;
	if (!fmtbits)
		fmtbits = SNDRV_PCM_FMTBIT_S16_LE;
	for (i = 0; i <= 12; i++)
		if (rates & (1ULL << i))
			ratebits |= 1U << i;
	if (!ratebits)
		ratebits = SNDRV_PCM_RATE_48000;
	/* evio extension: host-requested sound quality narrows the advertised parameters. */
	if (evio_snd_bits_req) {
		u64 rb = 0;

		switch (evio_snd_bits_req) {
		case 8: rb = SNDRV_PCM_FMTBIT_U8; break;
		case 16: rb = SNDRV_PCM_FMTBIT_S16_LE; break;
		case 24: rb = SNDRV_PCM_FMTBIT_S24_3LE; break;
		case 32: rb = SNDRV_PCM_FMTBIT_S32_LE; break;
		default: break;
		}
		if (rb)
			fmtbits &= rb;
		if (!fmtbits)
			fmtbits = rb ? rb : SNDRV_PCM_FMTBIT_S16_LE;
	}
	if (evio_snd_rate_req) {
		unsigned int rb = 0;
		static const u32 rate_tbl[13] = {5512, 8000, 11025, 16000, 22050, 32000, 44100,
						 48000, 64000, 88200, 96000, 176400, 192000};
		int idx;

		for (idx = 0; idx < 13; idx++)
			if (rate_tbl[idx] == evio_snd_rate_req) {
				rb = 1U << idx;
				break;
			}
		if (rb)
			ratebits = rb;
	}

	runtime->hw.info = SNDRV_PCM_INFO_MMAP | SNDRV_PCM_INFO_MMAP_VALID |
			   SNDRV_PCM_INFO_INTERLEAVED | SNDRV_PCM_INFO_BATCH |
			   SNDRV_PCM_INFO_BLOCK_TRANSFER;
	runtime->hw.formats = fmtbits;
	runtime->hw.rates = ratebits;
	runtime->hw.rate_min = 5512;
	runtime->hw.rate_max = 192000;
	runtime->hw.channels_min = chmin ? chmin : 1;
	runtime->hw.channels_max = chmax ? chmax : 2;
	if (evio_snd_ch_req) {
		runtime->hw.channels_min = evio_snd_ch_req;
		runtime->hw.channels_max = evio_snd_ch_req;
	}
	if (evio_snd_rate_req) {
		runtime->hw.rate_min = evio_snd_rate_req;
		runtime->hw.rate_max = evio_snd_rate_req;
	}
	runtime->hw.buffer_bytes_max = 64 * 1024;
	runtime->hw.period_bytes_min = 256;
	runtime->hw.period_bytes_max = 32 * 1024;
	runtime->hw.periods_min = 2;
	runtime->hw.periods_max = 16;
	runtime->hw.fifo_size = 0;
	snd_pcm_set_sync(substream);
	return 0;
}

static int evsnd_close(struct snd_pcm_substream *substream)
{
	(void)substream;
	return 0;
}

static int evsnd_hw_params(struct snd_pcm_substream *substream,
			   struct snd_pcm_hw_params *params)
{
	struct evaux_dev *d = snd_pcm_substream_chip(substream);
	snd_pcm_format_t fmt = params_format(params);
	unsigned int rate = params_rate(params);
	unsigned int ch = params_channels(params);
	u32 period_bytes;
	u8 vfmt = evsnd_virtio_format(fmt);
	u8 vrate = evsnd_virtio_rate(rate);
	int rc;

	if (vfmt == 0xff || vrate == 0xff)
		return -EINVAL;
	if (evio_snd_rate_req && rate != evio_snd_rate_req)
		return -EINVAL;
	if (evio_snd_ch_req && ch != evio_snd_ch_req)
		return -EINVAL;
	if (evio_snd_bits_req &&
	    (unsigned int)(snd_pcm_format_physical_width(fmt)) != evio_snd_bits_req)
		return -EINVAL;
	d->snd_fmt = vfmt;
	d->snd_rate = vrate;
	d->snd_channels = (u8)ch;
	d->snd_frame_bytes = (u32)(snd_pcm_format_physical_width(fmt) / 8) * ch;
	if (!d->snd_frame_bytes)
		return -EINVAL;
	d->snd_buffer_bytes = params_buffer_bytes(params);
	period_bytes = (u32)params_period_size(params) * d->snd_frame_bytes;
	if (!period_bytes)
		return -EINVAL;
	d->snd_period_bytes = period_bytes;
	rc = virtio_snd_pcm_setup_inst(0, d->snd_stream_id, d->snd_buffer_bytes,
				  d->snd_period_bytes, d->snd_channels,
				  d->snd_fmt, d->snd_rate);
	if (rc != 0)
		return -EIO;
	return 0;
}

static int evsnd_hw_free(struct snd_pcm_substream *substream)
{
	struct evaux_dev *d = snd_pcm_substream_chip(substream);

	(void)virtio_snd_pcm_release_inst(0, d->snd_stream_id);
	return 0;
}

static int evsnd_prepare(struct snd_pcm_substream *substream)
{
	struct evaux_dev *d = snd_pcm_substream_chip(substream);
	int rc;

	d->snd_hw_ptr = 0;
	rc = virtio_snd_pcm_setup_inst(0, d->snd_stream_id, d->snd_buffer_bytes,
				  d->snd_period_bytes, d->snd_channels,
				  d->snd_fmt, d->snd_rate);
	if (rc != 0)
		return -EIO;
	return 0;
}

static int evsnd_trigger(struct snd_pcm_substream *substream, int cmd)
{
	struct evaux_dev *d = snd_pcm_substream_chip(substream);

	switch (cmd) {
	case SNDRV_PCM_TRIGGER_START:
	case SNDRV_PCM_TRIGGER_RESUME:
	case SNDRV_PCM_TRIGGER_PAUSE_RELEASE:
		if (virtio_snd_pcm_start_inst(0, d->snd_stream_id, 1) != 0)
			return -EIO;
		d->snd_hw_ptr = 0;
		d->snd_running = 1;
		wake_up_process(d->snd_thread);
		return 0;
	case SNDRV_PCM_TRIGGER_STOP:
	case SNDRV_PCM_TRIGGER_SUSPEND:
	case SNDRV_PCM_TRIGGER_PAUSE_PUSH:
		d->snd_running = 0;
		(void)virtio_snd_pcm_start_inst(0, d->snd_stream_id, 0);
		return 0;
	default:
		return -EINVAL;
	}
}

static snd_pcm_uframes_t evsnd_pointer(struct snd_pcm_substream *substream)
{
	struct evaux_dev *d = snd_pcm_substream_chip(substream);

	return d->snd_hw_ptr;
}

static const struct snd_pcm_ops evsnd_pcm_ops = {
	.open = evsnd_open,
	.close = evsnd_close,
	.hw_params = evsnd_hw_params,
	.hw_free = evsnd_hw_free,
	.prepare = evsnd_prepare,
	.trigger = evsnd_trigger,
	.pointer = evsnd_pointer,
};

/* Push queued PCM data from the ALSA ring buffer to the virtio-snd txq one
 * period at a time, advancing hw_ptr and signalling ALSA after each period. */
static int evsnd_thread(void *arg)
{
	struct evaux_dev *d = arg;
	u8 *tmp = kmalloc(32 * 1024, GFP_KERNEL);
	s64 next_period_ns = 0;

	if (!tmp)
		return -ENOMEM;
	while (!kthread_should_stop() && !d->snd_stop) {
		struct snd_pcm_substream *substream = d->snd_sub;
		struct snd_pcm_runtime *runtime;
		unsigned long flags;
		snd_pcm_uframes_t hw_avail, period_frames, frames, pos;
		size_t bytes, off;
		int rc;

		if (!d->snd_running || !substream) {
			msleep(2);
			continue;
		}
		runtime = substream->runtime;
		if (!runtime || (runtime->state != SNDRV_PCM_STATE_RUNNING &&
				 runtime->state != SNDRV_PCM_STATE_DRAINING)) {
			msleep(2);
			continue;
		}
		snd_pcm_stream_lock_irqsave(substream, flags);
		if (runtime->state != SNDRV_PCM_STATE_RUNNING &&
		    runtime->state != SNDRV_PCM_STATE_DRAINING) {
			snd_pcm_stream_unlock_irqrestore(substream, flags);
			continue;
		}
		hw_avail = snd_pcm_playback_hw_avail(runtime);
		period_frames = runtime->period_size;
		if (hw_avail < period_frames || !runtime->dma_area) {
			if (runtime->state == SNDRV_PCM_STATE_DRAINING &&
			    snd_pcm_playback_avail(runtime) >= runtime->buffer_size) {
				/* nothing left to play: let ALSA finish the drain */
				snd_pcm_period_elapsed_under_stream_lock(substream);
			}
			snd_pcm_stream_unlock_irqrestore(substream, flags);
			msleep(1);
			continue;
		}
		frames = period_frames;
		bytes = frames * d->snd_frame_bytes;
		if (bytes > 32 * 1024)
			bytes = 32 * 1024;
		pos = runtime->status->hw_ptr % runtime->buffer_size;
		off = pos * d->snd_frame_bytes;
		if (off + bytes <= runtime->dma_bytes) {
			memcpy(tmp, runtime->dma_area + off, bytes);
		} else {
			size_t first = runtime->dma_bytes - off;
			memcpy(tmp, runtime->dma_area + off, first);
			memcpy(tmp + first, runtime->dma_area, bytes - first);
		}
		snd_pcm_stream_unlock_irqrestore(substream, flags);

		/* Real-time pacing: the evio snd path must consume at the PCM rate like the
		 * native virtio-snd backend does (48kHz period = period_frames/rate seconds), or
		 * ALSA's hw_ptr races ahead of real playback. Sleep until the period's due time
		 * before submitting it; the native virtio-snd also paces one period per
		 * interrupt at the same period duration. */
		{
			s64 now = ktime_get_ns();

			if (next_period_ns == 0)
				next_period_ns = now;
			if (now < next_period_ns) {
				u64 wait = (u64)(next_period_ns - now);

				snd_pcm_stream_unlock_irqrestore(substream, flags);
				usleep_range_state((unsigned int)(wait / 1000 >= 1 ? wait / 1000 : 1),
						   (unsigned int)(wait / 1000 + 200),
						   TASK_INTERRUPTIBLE);
				continue;
			}
		}
		rc = virtio_snd_pcm_write_inst(0, d->snd_stream_id, tmp, bytes);
		if (rc < 0) {
			msleep(2);
			continue;
		}
		{
			static const u32 rate_tbl[13] = {5512, 8000, 11025, 16000, 22050, 32000, 44100,
							  48000, 64000, 88200, 96000, 176400, 192000};
			u64 rate_hz = d->snd_rate < 13 ? rate_tbl[d->snd_rate] : 48000;
			unsigned long pframes = frames ? frames : 1;

			d->snd_period_ns = (u64)pframes * 1000000000ULL / rate_hz;
			{
				s64 now = ktime_get_ns();

				next_period_ns = (next_period_ns == 0 ? now : next_period_ns) + (s64)d->snd_period_ns;
				if (next_period_ns < now)
					next_period_ns = now;
			}
		}
		snd_pcm_stream_lock_irqsave(substream, flags);
		if (runtime->state == SNDRV_PCM_STATE_RUNNING ||
		    runtime->state == SNDRV_PCM_STATE_DRAINING) {
			d->snd_hw_ptr = (d->snd_hw_ptr + frames) % runtime->buffer_size;
			snd_pcm_period_elapsed_under_stream_lock(substream);
		}
		snd_pcm_stream_unlock_irqrestore(substream, flags);
	}
	kfree(tmp);
	return 0;
}

static void evsnd_free(struct evaux_dev *d)
{
	if (d->snd_thread) {
		d->snd_stop = 1;
		kthread_stop(d->snd_thread);
		d->snd_thread = NULL;
	}
	if (d->snd_card) {
		snd_card_free(d->snd_card);
		d->snd_card = NULL;
		d->snd_pcm = NULL;
		d->snd_sub = NULL;
	}
	virtio_snd_shutdown_inst(0);
}

static int evsnd_register(struct evaux_dev *d, struct pci_dev *pdev)
{
	struct snd_card *card = NULL;
	struct snd_pcm *pcm = NULL;
	struct snd_pcm_substream *sub;
	uint8_t dir = 0;
	uint32_t feats = 0, chmin = 0, chmax = 0;
	uint64_t formats = 0, rates = 0;
	uint32_t streams = 0;
	int rc, i;

	if (virtio_snd_init_pci_inst(0, &d->hal, &d->snd_bars) != 0)
		return -ENODEV;
	/* locate an OUTPUT stream */
	virtio_snd_counts_inst(0, NULL, &streams, NULL, NULL);
	for (i = 0; i < (int)streams && i < 8; i++) {
		dir = 0;
		if (virtio_snd_pcm_info_inst(0, i, &dir, &feats, &formats, &rates,
					(uint8_t *)&chmin, (uint8_t *)&chmax) == 0 &&
		    dir == 0) {
			d->snd_stream_id = (u32)i;
			break;
		}
	}
	if (i >= (int)streams || i >= 8) {
		virtio_snd_shutdown_inst(0);
		return -ENODEV;
	}
	rc = snd_card_new(&pdev->dev, -1, "evcore-snd", THIS_MODULE, 0, &card);
	if (rc < 0) {
		virtio_snd_shutdown_inst(0);
		return rc;
	}
	strscpy(card->driver, "evcore-snd", sizeof(card->driver));
	strscpy(card->shortname, "Easy Hypervisor virtio-snd", sizeof(card->shortname));
	snprintf(card->longname, sizeof(card->longname),
		 "Easy Hypervisor virtio-snd at %s", dev_name(&pdev->dev));
	rc = snd_pcm_new(card, "evcore-snd", 0, 1, 0, &pcm);
	if (rc < 0) {
		snd_card_free(card);
		virtio_snd_shutdown_inst(0);
		return rc;
	}
	pcm->nonatomic = true;
	pcm->private_data = d;
	strscpy(pcm->name, "Easy Hypervisor virtio-snd PCM", sizeof(pcm->name));
	snd_pcm_set_ops(pcm, SNDRV_PCM_STREAM_PLAYBACK, &evsnd_pcm_ops);
	rc = snd_pcm_set_managed_buffer_all(pcm, SNDRV_DMA_TYPE_CONTINUOUS, NULL,
					    64 * 1024, 64 * 1024);
	if (rc < 0) {
		snd_card_free(card);
		virtio_snd_shutdown_inst(0);
		return rc;
	}
	sub = pcm->streams[SNDRV_PCM_STREAM_PLAYBACK].substream;
	if (!sub) {
		snd_card_free(card);
		virtio_snd_shutdown_inst(0);
		return -ENODEV;
	}
	d->snd_card = card;
	d->snd_pcm = pcm;
	d->snd_sub = sub;
	d->snd_stop = 0;
	d->snd_running = 0;
	rc = snd_card_register(card);
	if (rc < 0) {
		d->snd_card = NULL;
		snd_card_free(card);
		virtio_snd_shutdown_inst(0);
		return rc;
	}
	d->snd_thread = kthread_run(evsnd_thread, d, "evcore-snd");
	if (IS_ERR(d->snd_thread)) {
		d->snd_thread = NULL;
		evsnd_free(d);
		return -ENOMEM;
	}
	return 0;
}
#endif

static int evaux_probe(struct pci_dev *pdev, const struct pci_device_id *id)
{
	struct evaux_dev *d;
	struct BarMap bars;
	int rc;

	(void)id;
	d = kzalloc(sizeof(*d), GFP_KERNEL);
	if (!d)
		return -ENOMEM;
	d->pdev = pdev;
	d->input_inst = -1;
	d->hctx.pdev = pdev;
	d->did = pdev->device;
	rc = pci_enable_device(pdev);
	if (rc)
		goto err_free;
	pci_set_master(pdev);
	dma_set_mask(&pdev->dev, DMA_BIT_MASK(64));
	dma_set_coherent_mask(&pdev->dev, DMA_BIT_MASK(64));
	rc = evaux_map_bars(d, &bars);
	if (rc)
		goto err_disable;
	evaux_hal_init(d);

	switch (d->did) {
	case 0x1044: { /* virtio-rng -> hwrng */
		struct EvRngTest t;

		ev_rng_selftest(&d->hal, &bars, &t);
		dev_info(&pdev->dev, "virtio-rng selftest %s (n1=%d n2=%d)\n",
			 t.pass ? "PASS" : "FAIL", t.n1, t.n2);
		if (virtio_rng_init_pci_inst(0, &d->hal, &bars) != 0) {
			rc = -ENODEV;
			goto err_unmap;
		}
		memset(&d->rng, 0, sizeof(d->rng));
		d->rng.name = "virtio-rng";
		d->rng.read = evaux_rng_read;
		d->rng.quality = 1024;
		rc = hwrng_register(&d->rng);
		if (rc) {
			dev_warn(&pdev->dev, "hwrng_register failed %d\n", rc);
			virtio_rng_shutdown_inst(0);
			goto err_unmap;
		}
		d->rng_registered = 1;
		dev_info(&pdev->dev, "virtio-rng registered as hwrng\n");
		break;
	}
	case 0x1052: { /* virtio-input -> evdev */
		struct EvInputTest t;
		uint8_t evb[128];
		int i;

		ev_input_selftest(&d->hal, &bars, &t);
		dev_info(&pdev->dev, "virtio-input selftest %s name=\"%s\"\n",
			 t.pass ? "PASS" : "FAIL", t.name);
		d->input_inst = virtio_input_alloc_inst();
		if (d->input_inst < 0 ||
		    virtio_input_init_pci_inst(d->input_inst, &d->hal, &bars) != 0) {
			rc = -ENODEV;
			goto err_unmap;
		}
		d->input = input_allocate_device();
		if (!d->input) {
			virtio_input_shutdown_inst(d->input_inst);
			virtio_input_free_inst(d->input_inst);
			d->input_inst = -1;
			rc = -ENOMEM;
			goto err_unmap;
		}
		d->input->name = "Easy Hypervisor virtio-input";
		d->input->phys = "evcore/input0";
		d->input->id.bustype = BUS_VIRTUAL;
		d->input->id.vendor = 0x1af4;
		d->input->id.product = 0x1052;
		d->input->id.version = 1;
		if (virtio_input_evbits_inst(d->input_inst, EV_KEY, evb) == 0) {
			for (i = 0; i < 128 * 8; i++)
				if (evb[i / 8] & (1 << (i % 8)))
					__set_bit(i, d->input->keybit);
		}
		__set_bit(EV_KEY, d->input->evbit);
		__set_bit(EV_SYN, d->input->evbit);
		if (virtio_input_evbits_inst(d->input_inst, EV_REL, evb) == 0) {
			int any = 0;
			for (i = 0; i < 128 * 8; i++)
				if (evb[i / 8] & (1 << (i % 8))) {
					__set_bit(i, d->input->relbit);
					any = 1;
				}
			if (any)
				__set_bit(EV_REL, d->input->evbit);
		}
		/* EV_ABS is not advertised: Linux refuses an absolute device without
		 * absinfo (EINVAL) and this shim does not provide axis ranges. */
		rc = input_register_device(d->input);
		if (rc) {
			dev_warn(&pdev->dev, "input_register_device failed %d\n", rc);
			input_free_device(d->input);
			d->input = NULL;
			virtio_input_shutdown_inst(d->input_inst);
			goto err_unmap;
		}
		init_waitqueue_head(&d->input_wq);
		d->input_irq = pci_alloc_irq_vectors(pdev, 2, 2, PCI_IRQ_MSIX | PCI_IRQ_MSI);
		if (d->input_irq > 1) {
			int irc = request_irq(pci_irq_vector(pdev, 1), evaux_input_irq,
					      IRQF_SHARED, "evcore-input", d);

			if (irc == 0) {
				d->input_irq_registered = true;
				dev_info(&pdev->dev, "virtio-input irq vector=%d\n",
					 pci_irq_vector(pdev, 1));
			}
		}
		d->input_stop = 0;
		d->input_irq_seen = 0;
		d->input_irq_pending = 0;
		d->input_thread = kthread_run(evaux_input_thread, d, "evcore-input");
		if (IS_ERR(d->input_thread))
			d->input_thread = NULL;
		dev_info(&pdev->dev, "virtio-input registered as evdev\n");
		break;
	}
	case 0x1045: { /* virtio-balloon */
		struct EvBalloonTest t;

		ev_balloon_selftest(&d->hal, &bars, &t);
		dev_info(&pdev->dev, "virtio-balloon selftest %s\n", t.pass ? "PASS" : "FAIL");
		if (virtio_balloon_init_pci(&d->hal, &bars) != 0) {
			rc = -ENODEV;
			goto err_unmap;
		}
		d->balloon_stop = 0;
		d->balloon_npages = 0;
		d->balloon_thread = kthread_run(evaux_balloon_thread, d, "evcore-balloon");
		if (IS_ERR(d->balloon_thread)) {
			rc = PTR_ERR(d->balloon_thread);
			d->balloon_thread = NULL;
			virtio_balloon_shutdown();
			goto err_unmap;
		}
		dev_info(&pdev->dev, "virtio-balloon registered as native balloon device\n");
		break;
	}
	case 0x1059: { /* virtio-snd */
		struct EvSndTest t;

		ev_snd_selftest(&d->hal, &bars, &t);
		dev_info(&pdev->dev, "virtio-snd selftest %s streams=%u\n",
			 t.pass ? "PASS" : "FAIL", t.streams);
#if defined(CONFIG_SND) && IS_ENABLED(CONFIG_SND_PCM)
		d->snd_bars = bars;
		rc = evsnd_register(d, pdev);
		if (rc) {
			dev_warn(&pdev->dev, "virtio-snd ALSA registration failed %d\n", rc);
			rc = 0;
		} else {
			dev_info(&pdev->dev, "virtio-snd registered as ALSA card\n");
		}
#endif
		break;
	}
	default:
		rc = -ENODEV;
		goto err_unmap;
	}
	dev_set_drvdata(&pdev->dev, d);
	return 0;

err_unmap:
	evaux_unmap_bars(d);
err_disable:
	pci_clear_master(pdev);
	pci_disable_device(pdev);
err_free:
	kfree(d);
	return rc;
}

static void evaux_remove(struct pci_dev *pdev)
{
	struct evaux_dev *d = dev_get_drvdata(&pdev->dev);

	if (!d)
		return;
	if (d->rng_registered)
		hwrng_unregister(&d->rng);
	if (d->did == 0x1044)
		virtio_rng_shutdown_inst(0);
	if (d->input_thread) {
		d->input_stop = 1;
		kthread_stop(d->input_thread);
		d->input_thread = NULL;
	}
	if (d->input) {
		input_unregister_device(d->input);
		d->input = NULL;
	}
	if (d->did == 0x1052)
		if (d->input_inst >= 0) {
			virtio_input_shutdown_inst(d->input_inst);
			virtio_input_free_inst(d->input_inst);
			d->input_inst = -1;
		}
#if defined(CONFIG_SND) && IS_ENABLED(CONFIG_SND_PCM)
	if (d->did == 0x1059 && d->snd_card)
		evsnd_free(d);
#endif
	if (d->balloon_thread) {
		int i;

		d->balloon_stop = 1;
		kthread_stop(d->balloon_thread);
		d->balloon_thread = NULL;
		/* Return every ballooned page to the kernel before tearing down. */
		for (i = d->balloon_npages - 1; i >= 0; i--) {
			uint32_t pfn = (uint32_t)page_to_pfn(d->balloon_pages[i]);

			(void)virtio_balloon_deflate(&pfn, 1);
			__free_page(d->balloon_pages[i]);
		}
		d->balloon_npages = 0;
		virtio_balloon_shutdown();
	}
	evaux_unmap_bars(d);
	pci_clear_master(pdev);
	pci_disable_device(pdev);
	kfree(d);
}

static const struct pci_device_id evaux_pci_ids[] = {
	{ PCI_DEVICE(0x1af4, 0x1044) }, /* rng */
	{ PCI_DEVICE(0x1af4, 0x1045) }, /* balloon */
	{ PCI_DEVICE(0x1af4, 0x1052) }, /* input */
	{ PCI_DEVICE(0x1af4, 0x1059) }, /* snd */
	{ 0 }
};
MODULE_DEVICE_TABLE(pci, evaux_pci_ids);

static struct pci_driver evaux_pci_driver = {
	.name = "evcore-aux",
	.id_table = evaux_pci_ids,
	.probe = evaux_probe,
	.remove = evaux_remove,
	.driver_managed_dma = true,
};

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
	{ PCI_DEVICE(0x1af4, 0x1000) },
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
	evcore_release_inbox(0x1000);
	rc = pci_register_driver(&evio_net_pci_driver);
	if (rc)
		pr_warn("evcore: evcore-net registration failed %d\n", rc);
	{
		static const u16 aux_ids[] = { 0x1044, 0x1045, 0x1052, 0x1059 };
		int i;

		for (i = 0; i < ARRAY_SIZE(aux_ids); i++)
			evcore_release_inbox(aux_ids[i]);
	}
	rc = pci_register_driver(&evaux_pci_driver);
	if (rc)
		pr_warn("evcore: evcore-aux registration failed %d\n", rc);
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
	pci_unregister_driver(&evaux_pci_driver);
	pci_unregister_driver(&evio_net_pci_driver);
	pci_unregister_driver(&evio_blk_pci_driver);
	pci_unregister_driver(&evcore_pci_driver);
}

module_init(evcore_init);
module_exit(evcore_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Easy Hypervisor evcore EVRP driver (virtio-serial)");
