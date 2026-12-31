/*
 * Haiku kernel driver shim (`evcore`) for the portable Rust virtio core.
 *
 * Legacy Haiku driver (BeOS-style device hooks) that implements the C
 * `HalTable` on top of Haiku kernel primitives:
 *   - PCI config space / enumeration: `bus_managers/pci/v1` module
 *     (get_nth_pci_info / read_pci_config / write_pci_config)
 *   - BAR MMIO: map_physical_memory(... B_ANY_KERNEL_ADDRESS ...)
 *   - DMA: create_area(B_CONTIGUOUS) + get_memory_map() -> physical address
 *   - time: system_time() / snooze()
 *
 * On init_driver() it scans every virtio PCI function (1af4:1040..107f),
 * initialises it with the shared Rust core (virtio_{blk,rng,balloon,net,
 * serial}_init_pci) and runs the shared self-tests. The report is both
 * logged via dprintf() and published as `/dev/misc/evcore` (cat it).
 */
#include <Drivers.h>
#include <KernelExport.h>
#include <PCI.h>
#include <OS.h>
#include <SupportDefs.h>
#include <fcntl.h>
#include <dirent.h>
#include <sys/stat.h>
#include <stdbool.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "evcore_abi.h"
#include <drivers/random.h>
#include <Drivers.h>
#include <ether_driver.h>
#include <net_device.h>
#include <net_buffer.h>
#include <net/if.h>
#include <net/if_types.h>
#include <net/if_media.h>
#include <ethernet.h>
#include <private/audio/hmulti_audio.h>

#define EVIO_BLK_MAX 4

extern void *malloc(size_t);
extern void free(void *);

#define EVCORE_DEVICE_NAME	"evcore"
#define EVCORE_CONTROL_RERUN	0x1000

static const char *sDeviceNames[EVIO_BLK_MAX + 3];
static char sReport[4096];
static size_t sReportLen;

static void
report(const char *fmt, ...)
{
	va_list ap;
	char buf[512];
	int n;

	va_start(ap, fmt);
	n = vsnprintf(buf, sizeof(buf), fmt, ap);
	va_end(ap);
	if (n < 0)
		return;
	if ((size_t)n >= sizeof(buf))
		n = (int)sizeof(buf) - 1;
	dprintf("evcore: %s", buf);
	if (sReportLen + (size_t)n < sizeof(sReport)) {
		memcpy(sReport + sReportLen, buf, (size_t)n);
		sReportLen += (size_t)n;
		sReport[sReportLen] = '\0';
	}
}


/* ---- EVRP server over virtio-serial (same protocol as the other shims) ---- */

extern int _kern_open(int fd, const char *path, int openMode, int perms);
extern ssize_t _kern_read(int fd, off_t pos, void *buffer, size_t bufferSize);
extern ssize_t _kern_write(int fd, off_t pos, const void *buffer, size_t bufferSize);
extern status_t _kern_close(int fd);
extern int _kern_open_dir(int fd, const char *path);
extern ssize_t _kern_read_dir(int fd, struct dirent *buffer, size_t bufferSize, uint32 maxCount);
extern status_t _kern_read_stat(int fd, const char *path, bool traverseLink, struct stat *stat, size_t statSize);
extern status_t _kern_unlink(int fd, const char *path);
extern status_t _kern_create_dir(int fd, const char *path, int perms);
extern status_t _kern_remove_dir(int fd, const char *path);
extern status_t _kern_fsync(int fd, bool dataOnly);
extern thread_id load_image_etc(int32 argCount, const char *const *args,
	const char *const *env, int32 priority, team_id parentID, uint32 flags);
extern status_t wait_for_thread_etc(thread_id id, uint32 flags, bigtime_t timeout, status_t *returnCode);
extern status_t kill_team(team_id team);
extern status_t system_shutdown(bool reboot);
extern thread_id spawn_kernel_thread(thread_func function, const char *name, int32 priority, void *arg);

static uint8_t sRngSeed[64];
static int sRngSeedLen;

static status_t
evcore_rng_seed_thread(void *arg)
{
	(void)arg;
	random_for_controller_interface *rndMod = NULL;
	int tries;
	int fd = -1;

	/* Legacy add-on init_driver() runs before the device manager initialises
	 * the random bus manager (yarrow_init); get_module() would succeed too
	 * early and enqueue into a NULL state.  Wait until devfs publishes
	 * /dev/urandom, which happens after yarrow_init, then enqueue. */
	for (tries = 0; tries < 600 && fd < 0; tries++) {
		snooze(100000);
		fd = _kern_open(-1, "/dev/urandom", O_RDONLY | O_CLOEXEC, 0);
	}
	if (fd >= 0)
		_kern_close(fd);
	if (tries >= 600) {
		report("virtio-rng: /dev/urandom never appeared\n");
		return B_ERROR;
	}
	if (get_module(RANDOM_FOR_CONTROLLER_MODULE_NAME,
	    (module_info **)&rndMod) == B_OK && rndMod != NULL) {
		if (sRngSeedLen > 0) {
			int i;
			for (i = 0; (i + 1) * (int)sizeof(uint64) <= sRngSeedLen; i++) {
				uint64 v;
				memcpy(&v, sRngSeed + i * sizeof(uint64), sizeof(v));
				rndMod->queue_randomness(v);
			}
			report("virtio-rng added %d bytes to Haiku random(4)\n",
				sRngSeedLen);
		}
		put_module(RANDOM_FOR_CONTROLLER_MODULE_NAME);
		return B_OK;
	}
	report("virtio-rng: random controller module unavailable\n");
	return B_ERROR;
}
extern status_t resume_thread(thread_id thread);

#define EVCORE_B_WAIT_TILL_LOADED 0x01

static int32_t
ops_read_file(void *ctx, const uint8_t *path, size_t plen, uint64_t off,
	uint8_t *buf, size_t len)
{
	char p[512];
	int fd;
	ssize_t n;

	(void)ctx;
	if (ev_path(path, plen, p, sizeof(p)) < 0)
		return -22;
	fd = _kern_open(-1, p, O_RDONLY, 0);
	if (fd < 0)
		return -2;
	n = _kern_read(fd, (off_t)off, buf, len);
	_kern_close(fd);
	return n < 0 ? -5 : (int32_t)n;
}

static int32_t
ops_write_file(void *ctx, const uint8_t *path, size_t plen, uint64_t off,
	const uint8_t *data, size_t len)
{
	char p[512];
	int fd;
	ssize_t n;

	(void)ctx;
	if (ev_path(path, plen, p, sizeof(p)) < 0)
		return -22;
	fd = _kern_open(-1, p, O_WRONLY | O_CREAT, 0644);
	if (fd < 0)
		return -2;
	n = _kern_write(fd, (off_t)off, data, len);
	(void)_kern_fsync(fd, false);
	_kern_close(fd);
	return n < 0 ? -5 : (int32_t)n;
}

static int32_t
ops_stat_file(void *ctx, const uint8_t *path, size_t plen, uint64_t *size,
	uint32_t *mode, uint64_t *mtime, uint8_t *is_dir, uint8_t *symlink)
{
	char p[512];
	struct stat st;

	(void)ctx;
	if (ev_path(path, plen, p, sizeof(p)) < 0)
		return -22;
	if (_kern_read_stat(-1, p, true, &st, sizeof(st)) != B_OK)
		return -2;
	*size = (uint64_t)st.st_size;
	*mode = (uint32_t)st.st_mode;
	*mtime = (uint64_t)st.st_mtim.tv_sec;
	*is_dir = S_ISDIR(st.st_mode) ? 1 : 0;
	*symlink = S_ISLNK(st.st_mode) ? 1 : 0;
	return 0;
}

static int32_t
ops_list_dir(void *ctx, const uint8_t *path, size_t plen, uint8_t *out, size_t cap)
{
	char p[512];
	int fd;
	char dentbuf[1024];
	size_t pos = 4;
	uint32_t count = 0;
	ssize_t n;

	(void)ctx;
	if (ev_path(path, plen, p, sizeof(p)) < 0)
		return -22;
	if (cap < 4)
		return -22;
	fd = _kern_open_dir(-1, p);
	if (fd < 0)
		return -2;
	for (;;) {
		memset(dentbuf, 0, sizeof(dentbuf));
		n = _kern_read_dir(fd, (struct dirent *)dentbuf, sizeof(dentbuf), 1);
		if (n <= 0)
			break;
		const struct dirent *de = (const struct dirent *)dentbuf;
		const char *name = de->d_name;
		size_t nl = strlen(name);
		if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0 || nl == 0)
			continue;
		if (pos + 4 + nl > cap)
			break;
		uint32_t l = (uint32_t)nl;
		memcpy(out + pos, &l, 4);
		pos += 4;
		memcpy(out + pos, name, nl);
		pos += nl;
		count++;
	}
	_kern_close(fd);
	memcpy(out, &count, 4);
	return (int32_t)pos;
}

static int32_t
ops_delete_file(void *ctx, const uint8_t *path, size_t plen, uint8_t recursive)
{
	char p[512];
	int32_t rc;

	if (ev_path(path, plen, p, sizeof(p)) < 0)
		return -22;
	rc = _kern_unlink(-1, p);
	if (rc == B_OK)
		return 0;
	if (recursive) {
		/* enumerate and delete children first */
		int fd = _kern_open_dir(-1, p);
		if (fd >= 0) {
			char dentbuf[1024];
			while (_kern_read_dir(fd, (struct dirent *)dentbuf, sizeof(dentbuf), 1) > 0) {
				const char *name = ((const struct dirent *)dentbuf)->d_name;
				if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0)
					continue;
				char sub[1024];
				size_t a = strlen(p), b = strlen(name);
				if (a + 1 + b + 1 > sizeof(sub))
					continue;
				memcpy(sub, p, a); sub[a] = '/'; memcpy(sub + a + 1, name, b + 1);
				ops_delete_file(ctx, (const uint8_t *)sub, a + 1 + b, 1);
			}
			_kern_close(fd);
		}
		rc = _kern_remove_dir(-1, p);
		if (rc == B_OK)
			return 0;
	}
	return -2;
}

/* Process table: output is redirected by the shell into /tmp files so we do not depend on
 * inherited file descriptors (the add-on runs in the kernel team). */
#define EVPROC_MAX 16
struct evproc {
	int used;
	thread_id thread;
	team_id team;
	uint64_t pid;
	uint64_t off_out;
	uint64_t off_err;
	int reaped;
	int32_t code;
	int32_t sig;
	char out_path[160];
	char err_path[160];
	char rc_path[160];
};
static struct evproc evprocs[EVPROC_MAX];
static uint32_t evspawn_seq;
static sem_id evproc_sem = -1;

static struct evproc *
evproc_find(uint64_t pid)
{
	for (int i = 0; i < EVPROC_MAX; i++)
		if (evprocs[i].used && evprocs[i].pid == pid)
			return &evprocs[i];
	return NULL;
}

/* single-quote a string for /bin/sh */
static size_t
sh_quote(char *out, size_t cap, const char *in, size_t len)
{
	size_t o = 0;
	if (o + 1 < cap) out[o++] = '\'';
	for (size_t i = 0; i < len && o + 5 < cap; i++) {
		if (in[i] == '\'') {
			out[o++] = '\''; out[o++] = '\\'; out[o++] = '\''; out[o++] = '\'';
		} else {
			out[o++] = in[i];
		}
	}
	if (o + 1 < cap) out[o++] = '\'';
	out[o < cap ? o : cap - 1] = '\0';
	return o;
}

static int32_t
ops_proc_spawn(void *ctx, const uint8_t *shell, size_t shell_len,
	const struct EvrpStr *argv, size_t argc, const uint8_t *cwd, size_t cwd_len,
	const struct EvrpStr *env, size_t envc, uint32_t timeout_sec, uint64_t *out_pid)
{
	char script[2048];
	size_t slen = 0;
	int slot = -1;
	char out_path[160], err_path[160], rc_path[160], script_path[160];
	static char shbin[16] = "/bin/sh";
	char *args[4];

	(void)ctx; (void)timeout_sec;
	if (evproc_sem < 0)
		evproc_sem = create_sem(1, "evproc");
	if (evproc_sem >= 0)
		acquire_sem(evproc_sem);
	for (int i = 0; i < EVPROC_MAX; i++)
		if (!evprocs[i].used) { slot = i; break; }
	if (slot < 0) {
		if (evproc_sem >= 0) release_sem(evproc_sem);
		return -12;
	}
	uint32_t seq = ++evspawn_seq;
	evprocs[slot].used = 1;
	evprocs[slot].pid = 0;
	if (evproc_sem >= 0) release_sem(evproc_sem);

	snprintf(out_path, sizeof(out_path), "/tmp/evcore-out-%08x", seq);
	snprintf(err_path, sizeof(err_path), "/tmp/evcore-err-%08x", seq);
	snprintf(rc_path, sizeof(rc_path), "/tmp/evcore-rc-%08x", seq);
	snprintf(script_path, sizeof(script_path), "/tmp/evcore-sh-%08x", seq);

	slen += (size_t)snprintf(script + slen, sizeof(script) - slen, "#!/bin/sh\n");
	if (cwd_len > 0 && cwd_len < 300) {
		char q[400];
		sh_quote(q, sizeof(q), (const char *)cwd, cwd_len);
		slen += (size_t)snprintf(script + slen, sizeof(script) - slen,
			"cd %s || exit 126\n", q);
	}
	/* Wrap the command in a group so the trailing redirection captures the entire
	 * shell line (Haiku's /bin/sh binds a trailing redirect to the last command only
	 * when the line is an && list). */
	slen += (size_t)snprintf(script + slen, sizeof(script) - slen, "{\n");
	if (shell_len > 0) {
		if (slen + shell_len + 8 < sizeof(script)) {
			memcpy(script + slen, shell, shell_len);
			slen += shell_len;
		}
	} else if (argc > 0) {
		for (size_t i = 0; i < argc && slen + 8 < sizeof(script); i++) {
			size_t l = argv[i].len;
			if (slen + 2 * l + 8 >= sizeof(script))
				break;
			script[slen++] = ' ';
			slen += sh_quote(script + slen, sizeof(script) - slen,
				(const char *)argv[i].p, l);
		}
	} else {
		if (evproc_sem >= 0) acquire_sem(evproc_sem);
		evprocs[slot].used = 0;
		if (evproc_sem >= 0) release_sem(evproc_sem);
		return -22;
	}
	slen += (size_t)snprintf(script + slen, sizeof(script) - slen,
		"\n} > %s 2>&1\n", out_path);
	slen += (size_t)snprintf(script + slen, sizeof(script) - slen,
		"echo $? > %s\n", rc_path);
	script[slen < sizeof(script) ? slen : sizeof(script) - 1] = '\0';

	int fd = _kern_open(-1, script_path, O_WRONLY | O_CREAT | O_TRUNC, 0755);
	if (fd < 0) {
		if (evproc_sem >= 0) acquire_sem(evproc_sem);
		evprocs[slot].used = 0;
		if (evproc_sem >= 0) release_sem(evproc_sem);
		return -5;
	}
	_kern_write(fd, 0, script, slen);
	_kern_close(fd);

	args[0] = shbin;
	args[1] = script_path;
	args[2] = NULL;
	char *envp[20];
	int en = 0;
	for (size_t i = 0; i < envc && en < 19; i++) {
		char *e = (char *)malloc(env[i].len + 1);
		if (!e) break;
		memcpy(e, env[i].p, env[i].len);
		e[env[i].len] = '\0';
		envp[en++] = e;
	}
	envp[en] = NULL;

	thread_id th = load_image_etc(2, (const char *const *)args,
		en ? (const char *const *)envp : NULL, B_NORMAL_PRIORITY, B_CURRENT_TEAM,
		EVCORE_B_WAIT_TILL_LOADED);
	for (int i = 0; i < en; i++)
		free(envp[i]);
	if (th < B_OK) {
		if (evproc_sem >= 0) acquire_sem(evproc_sem);
		evprocs[slot].used = 0;
		if (evproc_sem >= 0) release_sem(evproc_sem);
		return -5;
	}
	thread_info ti;
	team_id team = (team_id)th;
	if (_get_thread_info(th, &ti, sizeof(ti)) == B_OK)
		team = ti.team;
	resume_thread(th);

	if (evproc_sem >= 0) acquire_sem(evproc_sem);
	evprocs[slot].used = 1;
	evprocs[slot].thread = th;
	evprocs[slot].team = team;
	evprocs[slot].pid = (uint64_t)th;
	evprocs[slot].off_out = 0;
	evprocs[slot].off_err = 0;
	evprocs[slot].reaped = 0;
	evprocs[slot].code = 0;
	evprocs[slot].sig = 0;
	strcpy(evprocs[slot].out_path, out_path);
	strcpy(evprocs[slot].err_path, err_path);
	strcpy(evprocs[slot].rc_path, rc_path);
	if (evproc_sem >= 0) release_sem(evproc_sem);
	*out_pid = (uint64_t)th;
	return 0;
}

static ssize_t
evproc_read_new(const char *path, uint64_t *off, uint8_t *buf, size_t cap)
{
	int fd = _kern_open(-1, path, O_RDONLY, 0);
	if (fd < 0)
		return 0;
	ssize_t n = _kern_read(fd, (off_t)*off, buf, cap);
	_kern_close(fd);
	if (n > 0)
		*off += (uint64_t)n;
	return n > 0 ? n : 0;
}

static int32_t
ops_proc_poll(void *ctx, uint64_t pid, uint8_t *out, size_t outcap, size_t *outlen,
	uint8_t *err, size_t errcap, size_t *errlen, uint8_t *exited,
	int32_t *code, int32_t *sig)
{
	struct evproc *p;

	(void)ctx;
	if (evproc_sem >= 0) acquire_sem(evproc_sem);
	p = evproc_find(pid);
	if (!p) {
		if (evproc_sem >= 0) release_sem(evproc_sem);
		return -3;
	}
	*outlen = (size_t)evproc_read_new(p->out_path, &p->off_out, out, outcap);
	*errlen = (size_t)evproc_read_new(p->err_path, &p->off_err, err, errcap);
	if (!p->reaped && p->rc_path[0]) {
		int rfd = _kern_open(-1, p->rc_path, O_RDONLY, 0);
		if (rfd >= 0) {
			char rb[32];
			ssize_t rn = _kern_read(rfd, 0, rb, sizeof(rb) - 1);
			_kern_close(rfd);
			if (rn > 0) {
				rb[rn] = '\0';
				int32_t code = 0;
				for (char *q = rb; *q >= '0' && *q <= '9'; q++)
					code = code * 10 + (*q - '0');
				p->reaped = 1;
				p->code = code;
				p->sig = 0;
			}
		}
	}
	if (p->reaped) {
		*outlen += (size_t)evproc_read_new(p->out_path, &p->off_out,
			out + *outlen, outcap - *outlen);
		*errlen += (size_t)evproc_read_new(p->err_path, &p->off_err,
			err + *errlen, errcap - *errlen);
	}
	*exited = (uint8_t)p->reaped;
	*code = p->code;
	*sig = p->sig;
	if (evproc_sem >= 0) release_sem(evproc_sem);
	return 0;
}

static int32_t
ops_proc_kill(void *ctx, uint64_t pid)
{
	struct evproc *p;

	(void)ctx;
	if (evproc_sem >= 0) acquire_sem(evproc_sem);
	p = evproc_find(pid);
	if (!p) {
		if (evproc_sem >= 0) release_sem(evproc_sem);
		return -3;
	}
	int32_t rc = kill_team(p->team);
	if (evproc_sem >= 0) release_sem(evproc_sem);
	return rc >= B_OK || rc == B_BAD_TEAM_ID ? 0 : -3;
}

static volatile int sShutdownMode = -1;

static int32_t
ops_shutdown(void *ctx, uint8_t mode)
{
	(void)ctx;
	sShutdownMode = (int)mode;
	return 0;
}

static struct FileOpsTable sRpcOps = {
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

static struct BarMap sSerialBars;
static struct HalTable sSerialHal;
static volatile bool sSerialActive;
static int sSerialPort = -1;
static volatile bool sRpcEvio;
static int sHasSerial;

static status_t
evcore_rpc_thread(void *arg)
{
	(void)arg;
	while (sSerialActive) {
		if (sRpcEvio) {
			(void)evio_channel_poll();
			(void)virtio_rpc_poll_evio();
		} else {
			virtio_serial_poll();
			virtio_rpc_poll();
		}
		if (sShutdownMode >= 0) {
			snooze(150000);
			int mode = sShutdownMode;
			sShutdownMode = -1;
			system_shutdown(mode == 2);
		}
		snooze(2000);
	}
	return B_OK;
}

/* ---- HalTable glue ---- */

struct HalCtx {
	pci_module_info *pci;
	uint8 bus, dev, func;
};

static uint8 h_mmio_read8(void *ctx, size_t a) { (void)ctx; return *(volatile uint8 *)a; }
static void h_mmio_write8(void *ctx, size_t a, uint8 v) { (void)ctx; *(volatile uint8 *)a = v; }
static uint16 h_mmio_read16(void *ctx, size_t a) { (void)ctx; return *(volatile uint16 *)a; }
static void h_mmio_write16(void *ctx, size_t a, uint16 v) { (void)ctx; *(volatile uint16 *)a = v; }
static uint32 h_mmio_read32(void *ctx, size_t a) { (void)ctx; return *(volatile uint32 *)a; }
static void h_mmio_write32(void *ctx, size_t a, uint32 v) { (void)ctx; *(volatile uint32 *)a = v; }

static uint32
h_pci_read_config(void *ctx, uint16 off, uint8 len)
{
	struct HalCtx *c = ctx;
	return c->pci->read_pci_config(c->bus, c->dev, c->func, off, len);
}

static void
h_pci_write_config(void *ctx, uint16 off, uint8 len, uint32 val)
{
	struct HalCtx *c = ctx;
	c->pci->write_pci_config(c->bus, c->dev, c->func, off, len, val);
}

static int
h_dma_alloc(void *ctx, size_t len, size_t align, struct DmaBuf *out)
{
	(void)ctx;
	(void)align;
	size_t size = (len + B_PAGE_SIZE - 1) & ~(size_t)(B_PAGE_SIZE - 1);
	void *virt = NULL;
	physical_entry pe;
	area_id area = create_area("evcore dma", &virt, B_ANY_KERNEL_ADDRESS, size,
		B_CONTIGUOUS, B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA);
	if (area < B_OK)
		return 0;
	if (get_memory_map(virt, size, &pe, 1) < B_OK) {
		delete_area(area);
		return 0;
	}
	memset(virt, 0, size);
	out->virt = virt;
	out->dma = pe.address;
	out->len = size;
	return 1;
}

static void
h_dma_free(void *ctx, const struct DmaBuf *b)
{
	(void)ctx;
	area_id area = area_for(b->virt);
	if (area >= B_OK)
		delete_area(area);
}

static void h_dma_sync_for_device(void *ctx, const struct DmaBuf *b) { (void)ctx; (void)b; }
static void h_dma_sync_for_cpu(void *ctx, const struct DmaBuf *b) { (void)ctx; (void)b; }

static uint64
h_now_us(void *ctx)
{
	(void)ctx;
	return (uint64)(system_time() / 1000);
}

static void
h_delay_us(void *ctx, uint32 us)
{
	(void)ctx;
	snooze(us);
}

static size_t h_page_size(void *ctx) { (void)ctx; return B_PAGE_SIZE; }

static void
h_log(void *ctx, uint8 level, const uint8 *msg, size_t len)
{
	(void)ctx;
	char buf[256];
	size_t n = len < sizeof(buf) - 1 ? len : sizeof(buf) - 1;
	memcpy(buf, msg, n);
	buf[n] = '\0';
	dprintf("evcore[%u]: %s\n", level, buf);
}

static struct HalTable sHal;
static struct HalCtx sCtx;
static pci_module_info *sPci;

/* ---- native virtio-balloon page allocator glue ----
 * Haiku's page allocator API lives in private headers that are C++-heavy; the
 * ABI we need is tiny: a reservation is just a uint32 count, and vm_page's
 * first member is the physical page number.  All four symbols are exported
 * by the kernel with the KERNEL_BASE version. */
typedef unsigned long long ev_page_num_t;
struct ev_page_reservation { uint32 count; };
#define EV_PAGE_STATE_WIRED 6
#define EV_VM_PAGE_ALLOC_CLEAR 0x10
#define EV_VM_PRIORITY_SYSTEM 1
extern void vm_page_reserve_pages(struct ev_page_reservation*, uint32, int);
extern void vm_page_unreserve_pages(struct ev_page_reservation*);
extern void *vm_page_allocate_page(struct ev_page_reservation*, uint32);
extern void vm_page_free_etc(void *, void *, struct ev_page_reservation *);

#define EVBALLOON_MAX_PAGES 8192
static void *sBalloonPages[EVBALLOON_MAX_PAGES];
static int sBalloonNPages;
static struct HalTable sBalloonHal;
static struct HalCtx sBalloonCtx;

static status_t
evballoon_thread(void *arg)
{
	(void)arg;
	for (;;) {
		(void)virtio_balloon_config_actual();
		uint32 target = virtio_balloon_num_pages();
		while (virtio_balloon_actual() < target
			&& sBalloonNPages < EVBALLOON_MAX_PAGES) {
			struct ev_page_reservation res;
			virtio_balloon_config_actual();
			if (virtio_balloon_actual() >= target)
				break;
			vm_page_reserve_pages(&res, 1, EV_VM_PRIORITY_SYSTEM);
			void *page = vm_page_allocate_page(&res,
				EV_PAGE_STATE_WIRED | EV_VM_PAGE_ALLOC_CLEAR);
			vm_page_unreserve_pages(&res);
			if (page == NULL)
				break;
			uint32 pfn = (uint32)(*(ev_page_num_t *)page);
			if (virtio_balloon_inflate(&pfn, 1) != 1) {
				vm_page_free_etc(NULL, page, NULL);
				break;
			}
			sBalloonPages[sBalloonNPages++] = page;
		}
		while (virtio_balloon_actual() > target && sBalloonNPages > 0) {
			void *page = sBalloonPages[sBalloonNPages - 1];
			uint32 pfn = (uint32)(*(ev_page_num_t *)page);
			if (virtio_balloon_deflate(&pfn, 1) != 1)
				break;
			sBalloonNPages--;
			vm_page_free_etc(NULL, page, NULL);
		}
		snooze(100000);
	}
	return B_OK;
}

static int evio_blk_attach(struct BarMap *bars);
static int evio_net_attach(struct BarMap *bars);
static int evsnd_attach(struct BarMap *bars);

static int
map_bars(struct HalCtx *c, struct BarMap *bars)
{
	uint8 i = 0;
	for (; i < 6; i++) {
		uint32 bar = c->pci->read_pci_config(c->bus, c->dev, c->func,
			0x10 + i * 4, 4);
		if ((bar & 1) != 0)
			continue; /* I/O BAR */
		uint32 type = (bar >> 1) & 3;
		if (type == 1)
			continue;
		bool is64 = type == 2;
		uint64 addr = bar & ~0xf;
		uint64 size = 0;
		if (is64 && i < 5) {
			uint32 hi = c->pci->read_pci_config(c->bus, c->dev, c->func,
				0x10 + (i + 1) * 4, 4);
			addr |= (uint64)hi << 32;
			c->pci->write_pci_config(c->bus, c->dev, c->func, 0x10 + i * 4, 4, 0xffffffff);
			c->pci->write_pci_config(c->bus, c->dev, c->func, 0x10 + (i + 1) * 4, 4, 0xffffffff);
			uint32 lo_mask = c->pci->read_pci_config(c->bus, c->dev, c->func,
				0x10 + i * 4, 4) & ~0xf;
			uint32 hi_mask = c->pci->read_pci_config(c->bus, c->dev, c->func,
				0x10 + (i + 1) * 4, 4);
			c->pci->write_pci_config(c->bus, c->dev, c->func, 0x10 + i * 4, 4, bar);
			c->pci->write_pci_config(c->bus, c->dev, c->func, 0x10 + (i + 1) * 4, 4, hi);
			uint64 mask = ((uint64)hi_mask << 32) | lo_mask;
			size = (~mask) + 1;
		} else {
			c->pci->write_pci_config(c->bus, c->dev, c->func, 0x10 + i * 4, 4, 0xffffffff);
			uint32 mask = c->pci->read_pci_config(c->bus, c->dev, c->func,
				0x10 + i * 4, 4) & ~0xf;
			c->pci->write_pci_config(c->bus, c->dev, c->func, 0x10 + i * 4, 4, bar);
			size = (uint64)(0u - mask);
		}
		if (addr == 0 || size == 0)
			continue;
		void *mapped = NULL;
		area_id area = map_physical_memory("evcore bar", addr, size,
			B_ANY_KERNEL_ADDRESS,
			B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA, &mapped);
		if (area < B_OK)
			return 1;
		bars->bases[i] = (size_t)mapped;
		if (is64 && i < 5) {
			bars->bases[i + 1] = (size_t)mapped;
			i++;
		}
	}
	return 0;
}

static void
run_device(struct HalCtx *c, const pci_info *info)
{
	struct BarMap bars;
	memset(&bars, 0, sizeof(bars));

	if (map_bars(c, &bars) != 0) {
		report("device %04x: BAR map failed\n", info->device_id);
		return;
	}
	uint16 cmd = (uint16)c->pci->read_pci_config(c->bus, c->dev, c->func, 0x04, 2);
	cmd |= 0x6; /* memory space + bus master */
	cmd &= ~(0x0400 | 0x0700); /* disable INTx, MSI/MSI-X */
	c->pci->write_pci_config(c->bus, c->dev, c->func, 0x04, 2, cmd);

	uint32 type = info->device_id == 0x1000 ? 1u : info->device_id - 0x1040;
	if (type == 3 && sSerialActive) {
		report("serial already serving EVRP on port %d\n", sSerialPort);
		return;
	}
	if (type == 1) {
		(void)virtio_net_bench(&sHal, &bars);
		(void)evio_net_attach(&bars);
	} else if (type == 2) {
		(void)virtio_blk_bench(&sHal, &bars);
		(void)evio_blk_attach(&bars);
	} else if (type == 3) {
		int32 rc = virtio_serial_init_pci(&sHal, &bars);
		int32 port = -1;
		if (rc == 0) {
			for (int i = 0; i < 2000; i++) {
				virtio_serial_poll();
				port = virtio_serial_port();
				if (port > 0)
					break;
				snooze(1000);
			}
			if (port > 0) {
				rc = virtio_rpc_init(&sRpcOps, (const uint8_t *)"haiku",
					(const uint8_t *)"fileos-haiku-1");
				if (rc == 0) {
					sSerialBars = bars;
					sSerialHal = sHal;
					sSerialPort = port;
					sSerialActive = true;
					thread_id th = spawn_kernel_thread(evcore_rpc_thread,
						"evcore-rpc", B_NORMAL_PRIORITY, NULL);
					if (th >= B_OK)
						resume_thread(th);
					else
						sSerialActive = false;
					report("RPC server running on virtio-serial port %d (thread %d)\n",
						(int)port, (int)th);
				} else {
					report("virtio_rpc_init failed rc=%d\n", (int)rc);
				}
			}
		}
		report("serial init=%d port=%d -> SERIAL_TEST %s\n", (int)rc, (int)port,
			(rc == 0 && port > 0) ? "PASS" : "FAIL");
	} else if (type == 4) {
		struct EvRngTest r;
		ev_rng_selftest(&sHal, &bars, &r);
		report("rng feats=0x%llx n1=%d n2=%d data=%02x%02x%02x%02x -> RNG_TEST %s\n",
			(unsigned long long)r.feats, r.n1, r.n2, r.data[0], r.data[1],
			r.data[2], r.data[3], r.pass ? "PASS" : "FAIL");
		/* Re-init after the selftest shut the device down and hand the bytes to
		 * the kernel Yarrow RNG.  The random bus manager finishes initialising
		 * (yarrow_init) after legacy add-on init_driver runs, so enqueue from a
		 * short-lived kernel thread that waits for it. */
		if (virtio_rng_init_pci_inst(0, &sHal, &bars) == 0) {
			uint8_t rnd[64];
			int n = virtio_rng_read_inst(0, rnd, sizeof(rnd));
			if (n > 0) {
				sRngSeedLen = n > (int)sizeof(sRngSeed) ? (int)sizeof(sRngSeed) : n;
				memcpy(sRngSeed, rnd, (size_t)sRngSeedLen);
				thread_id th = spawn_kernel_thread(evcore_rng_seed_thread,
					"evcore-rngseed", B_NORMAL_PRIORITY, NULL);
				if (th >= B_OK)
					resume_thread(th);
				else
					report("virtio-rng: couldn't spawn seed thread\n");
			} else {
				virtio_rng_shutdown_inst(0);
			}
		}
	} else if (type == 5) {
		struct EvBalloonTest r;
		ev_balloon_selftest(&sHal, &bars, &r);
		report("balloon feats=0x%llx num=%u inf=%d actual_inf=%u def=%d actual_def=%u -> BALLOON_TEST %s\n",
			(unsigned long long)r.feats, r.num_pages, r.inf_rc,
			r.actual_after_inf, r.def_rc, r.actual_after_def,
			r.pass ? "PASS" : "FAIL");
		if (virtio_balloon_init_pci(&sHal, &bars) == 0) {
			sBalloonCtx = sCtx;
			sBalloonHal = sHal;
			sBalloonHal.ctx = &sBalloonCtx;
			sBalloonNPages = 0;
			thread_id th = spawn_kernel_thread(evballoon_thread,
				"evballoon", B_NORMAL_PRIORITY, NULL);
			if (th >= B_OK) {
				resume_thread(th);
				report("virtio-balloon registered as native balloon device\n");
			} else {
				virtio_balloon_shutdown();
			}
		}
	} else if (type == 18) {
		struct EvInputTest r;
		ev_input_selftest(&sHal, &bars, &r);
		report("input name=\"%s\" has_key=%d feats=0x%llx -> INPUT_TEST %s\n",
			r.name, r.has_key, (unsigned long long)r.feats,
			r.pass ? "PASS" : "FAIL");
	} else if (type == 16) {
		struct EvioGpuTest r;
		ev_gpu_selftest(&sHal, &bars, &r);
		report("gpu disp=%ux%u fb=%ux%u flush=%d -> GPU_TEST %s\n",
			r.disp_w, r.disp_h, r.width, r.height, r.flush_rc,
			r.pass ? "PASS" : "FAIL");
	} else if (type == 25) {
		(void)virtio_snd_bench(&sHal, &bars);
		(void)evsnd_attach(&bars);
	} else if (type == 42) {
		struct EvEvioTest r;
		if (!sHasSerial) {
			int32 rc = evio_channel_init_pci(&sHal, &bars);
			if (rc == 0)
				rc = evio_channel_connect(1);
			for (int i = 0; rc == 0 && i < 2000; i++) {
				(void)evio_channel_poll();
				if (evio_channel_state() == 2)
					break;
				snooze(1000);
			}
			if (rc == 0 && evio_channel_state() == 2) {
				rc = virtio_rpc_init(&sRpcOps, (const uint8_t *)"haiku",
					(const uint8_t *)"fileos-haiku-1");
				if (rc == 0) {
					sSerialBars = bars;
					sSerialHal = sHal;
					sRpcEvio = true;
					sSerialActive = true;
					thread_id th = spawn_kernel_thread(evcore_rpc_thread,
						"evcore-rpc", B_NORMAL_PRIORITY, NULL);
					if (th >= B_OK)
						resume_thread(th);
					else
						sSerialActive = false;
					report("EVRP RPC server running on evio-channel (thread %d)\n",
						(int)th);
				} else {
					report("virtio_rpc_init failed rc=%d\n", (int)rc);
				}
			} else {
				report("evio-channel connect failed rc=%d state=%d\n",
					(int)rc, evio_channel_state());
			}
			return;
		}
		ev_evio_selftest(&sHal, &bars, &r);
		report("evio-channel state=%d send=%d recv=%d data=%.32s -> EVIO_CHANNEL_TEST %s\n",
			r.state, r.send_rc, r.recv_rc, r.data, r.ch_pass ? "PASS" : "FAIL");
	} else if (type == 43) {
		struct EvEvioTest r;
		if (!sHasSerial) {
			/* evio-channel owns the shared dma_pool in RPC mode */
			return;
		}
		ev_evio_selftest(&sHal, &bars, &r);
		report("evio-shmem base=%llx size=%llu notify=%d -> EVIO_SHMEM_TEST %s\n",
			(unsigned long long)r.shm_base, (unsigned long long)r.shm_size,
			r.shm_notify_rc, r.shm_pass ? "PASS" : "FAIL");
	}
}

static void
run_all(void)
{
	sReportLen = 0;
	sReport[0] = '\0';
	if (sPci == NULL)
		return;
	sHal.ctx = &sCtx;
	sHal.mmio_read8 = h_mmio_read8;
	sHal.mmio_write8 = h_mmio_write8;
	sHal.mmio_read16 = h_mmio_read16;
	sHal.mmio_write16 = h_mmio_write16;
	sHal.mmio_read32 = h_mmio_read32;
	sHal.mmio_write32 = h_mmio_write32;
	sHal.pci_read_config = h_pci_read_config;
	sHal.pci_write_config = h_pci_write_config;
	sHal.dma_alloc = h_dma_alloc;
	sHal.dma_free = h_dma_free;
	sHal.dma_sync_for_device = h_dma_sync_for_device;
	sHal.dma_sync_for_cpu = h_dma_sync_for_cpu;
	sHal.now_us = h_now_us;
	sHal.delay_us = h_delay_us;
	sHal.page_size = h_page_size;
	sHal.log = h_log;
	sCtx.pci = sPci;

	int found = 0;
	sHasSerial = 0;
	for (long index = 0;; index++) {
		pci_info info;
		memset(&info, 0, sizeof(info));
		if (sPci->get_nth_pci_info(index, &info) != B_OK)
			break;
		if (info.vendor_id == 0x1af4 && info.device_id == 0x1043)
			sHasSerial = 1;
	}
	for (long index = 0;; index++) {
		pci_info info;
		memset(&info, 0, sizeof(info));
		if (sPci->get_nth_pci_info(index, &info) != B_OK)
			break;
		if (info.vendor_id != 0x1af4 ||
		    (info.device_id < 0x1040 && info.device_id != 0x1000) ||
		    info.device_id > 0x107f)
			continue;
		sCtx.bus = info.bus;
		sCtx.dev = info.device;
		sCtx.func = info.function;
		found++;
		report("device %02x:%02x.%x id=%04x\n", info.bus, info.device,
			info.function, info.device_id);
		run_device(&sCtx, &info);
	}
	if (found == 0)
		report("no virtio PCI devices found\n");
}


/* ---- real virtio-blk block device (legacy disk device) ---- */

#define EVIO_BLK_PREFIX "disk/virtual/evio-blk/"
static const char *sBlkNames[EVIO_BLK_MAX + 1];
static int sBlkInst[EVIO_BLK_MAX];
static uint64 sBlkCap[EVIO_BLK_MAX];
static int sBlkCount;
static char sBlkNameBuf[EVIO_BLK_MAX][64];

static int
evio_blk_index(const char *name)
{
	for (int i = 0; i < sBlkCount; i++) {
		if (sBlkNames[i] != NULL && strcmp(sBlkNames[i], name) == 0)
			return i;
	}
	return -1;
}

static status_t
evio_blk_open(const char *name, uint32 flags, void **cookie)
{
	int idx = evio_blk_index(name);
	if (idx < 0)
		return B_ENTRY_NOT_FOUND;
	*cookie = (void *)(intptr_t)idx;
	return B_OK;
}

static status_t
evio_blk_close(void *cookie)
{
	(void)cookie;
	return B_OK;
}

static status_t
evio_blk_free(void *cookie)
{
	(void)cookie;
	return B_OK;
}

static status_t
evio_blk_read(void *cookie, off_t pos, void *buf, size_t *len)
{
	int idx = (int)(intptr_t)cookie;
	if (idx < 0 || idx >= sBlkCount)
		return B_BAD_VALUE;
	if (pos < 0 || (uint64)pos >= sBlkCap[idx] * 512)
		return B_BAD_VALUE;
	uint64 total = sBlkCap[idx] * 512;
	size_t n = *len;
	if ((uint64)pos + n > total)
		n = (size_t)(total - (uint64)pos);
	uint8 *bounce = (uint8 *)malloc(32768);
	if (bounce == NULL)
		return B_NO_MEMORY;
	size_t done = 0;
	status_t status = B_OK;
	while (done < n) {
		size_t chunk = n - done;
		if (chunk > 32768)
			chunk = 32768;
		int rc = virtio_blk_read_inst(sBlkInst[idx], ((uint64)pos + done) / 512,
			bounce, chunk);
		if (rc < 0) {
			status = B_IO_ERROR;
			break;
		}
		if (user_memcpy((uint8 *)buf + done, bounce, chunk) != B_OK) {
			status = B_BAD_ADDRESS;
			break;
		}
		done += chunk;
	}
	free(bounce);
	if (status != B_OK)
		return status;
	*len = n;
	return B_OK;
}

static status_t
evio_blk_write(void *cookie, off_t pos, const void *buf, size_t *len)
{
	int idx = (int)(intptr_t)cookie;
	if (idx < 0 || idx >= sBlkCount)
		return B_BAD_VALUE;
	if (pos < 0 || (uint64)pos >= sBlkCap[idx] * 512)
		return B_BAD_VALUE;
	uint64 total = sBlkCap[idx] * 512;
	size_t n = *len;
	if ((uint64)pos + n > total)
		n = (size_t)(total - (uint64)pos);
	uint8 *bounce = (uint8 *)malloc(32768);
	if (bounce == NULL)
		return B_NO_MEMORY;
	size_t done = 0;
	status_t status = B_OK;
	while (done < n) {
		size_t chunk = n - done;
		if (chunk > 32768)
			chunk = 32768;
		if (user_memcpy(bounce, (const uint8 *)buf + done, chunk) != B_OK) {
			status = B_BAD_ADDRESS;
			break;
		}
		int rc = virtio_blk_write_inst(sBlkInst[idx], ((uint64)pos + done) / 512,
			bounce, chunk);
		if (rc < 0) {
			status = B_IO_ERROR;
			break;
		}
		done += chunk;
	}
	free(bounce);
	if (status != B_OK)
		return status;
	*len = n;
	return B_OK;
}

static status_t
evio_blk_control(void *cookie, uint32 op, void *buf, size_t len)
{
	int idx = (int)(intptr_t)cookie;
	if (idx < 0 || idx >= sBlkCount)
		return B_BAD_VALUE;
	switch (op) {
	case B_GET_DEVICE_SIZE: {
		size_t size = (size_t)(sBlkCap[idx] * 512);
		return user_memcpy(buf, &size, sizeof(size));
	}
	case B_GET_MEDIA_STATUS: {
		status_t st = B_OK;
		return user_memcpy(buf, &st, sizeof(st));
	}
	case B_GET_GEOMETRY: {
		if (buf == NULL || len > sizeof(device_geometry))
			return B_BAD_VALUE;
		device_geometry g;
		memset(&g, 0, sizeof(g));
		g.bytes_per_sector = 512;
		g.sectors_per_track = 63;
		g.head_count = 16;
		g.cylinder_count = (uint32)(sBlkCap[idx] / (63 * 16));
		g.device_type = B_DISK;
		g.removable = false;
		g.read_only = false;
		g.write_once = false;
		g.bytes_per_physical_sector = 512;
		return user_memcpy(buf, &g, len);
	}
	case B_GET_ICON_NAME:
		return user_strlcpy((char *)buf, "devices/drive-harddisk",
			B_FILE_NAME_LENGTH);
	case B_GET_VECTOR_ICON: {
		if (buf == NULL || len != sizeof(device_icon))
			return B_BAD_VALUE;
		device_icon icon;
		if (user_memcpy(&icon, buf, sizeof(icon)) != B_OK)
			return B_BAD_ADDRESS;
		icon.icon_size = 0;
		return user_memcpy(buf, &icon, sizeof(icon));
	}
	case B_FLUSH_DRIVE_CACHE:
		(void)virtio_blk_flush_inst(sBlkInst[idx]);
		return B_OK;
	default:
		return B_DEV_INVALID_IOCTL;
	}
}

static device_hooks sBlkHooks = {
	.open = evio_blk_open,
	.close = evio_blk_close,
	.free = evio_blk_free,
	.control = evio_blk_control,
	.read = evio_blk_read,
	.write = evio_blk_write,
};

static int
evio_blk_attach(struct BarMap *bars)
{
	if (sBlkCount >= EVIO_BLK_MAX)
		return -1;
	int inst = virtio_blk_alloc_inst();
	if (inst < 0)
		return -1;
	int rc = virtio_blk_init_pci_inst(inst, &sHal, bars);
	if (rc != 0) {
		virtio_blk_free_inst(inst);
		return -1;
	}
	uint64 cap = virtio_blk_capacity_inst(inst);
	if (cap == 0) {
		virtio_blk_shutdown_inst(inst);
		return -1;
	}
	int idx = sBlkCount++;
	sBlkInst[idx] = inst;
	sBlkCap[idx] = cap;
	snprintf(sBlkNameBuf[idx], sizeof(sBlkNameBuf[idx]),
		EVIO_BLK_PREFIX "%d/raw", idx);
	sBlkNames[idx] = sBlkNameBuf[idx];
	sBlkNames[idx + 1] = NULL;
	report("virtio-blk %s cap=%llu -> real block device\n",
		sBlkNames[idx], (unsigned long long)cap);
	return 0;
}

/* ---- real virtio-net network device (legacy /dev/net/evio_net + generic ethernet module) ---- */

static struct {
	int inst;
	sem_id link_sem;
} sEvioNet;
static int sEvioNetInst = -1;

static status_t
evio_net_open(const char *name, uint32 flags, void **cookie)
{
	(void)name; (void)flags;
	if (sEvioNetInst < 0)
		return B_ENTRY_NOT_FOUND;
	*cookie = &sEvioNet;
	return B_OK;
}

static status_t
evio_net_close(void *cookie)
{
	(void)cookie;
	return B_OK;
}

static status_t
evio_net_free(void *cookie)
{
	(void)cookie;
	return B_OK;
}

static status_t
evio_net_read(void *cookie, off_t pos, void *buf, size_t *len)
{
	(void)cookie; (void)pos;
	if (sEvioNetInst < 0)
		return B_BAD_VALUE;
	uint8 frame[2048];
	int n;
	for (;;) {
		n = virtio_net_rx_inst(sEvioNetInst, frame, sizeof(frame));
		if (n > 0)
			break;
		snooze(2000);
	}
	size_t want = *len < (size_t)n ? *len : (size_t)n;
	if (user_memcpy(buf, frame, want) != B_OK)
		return B_BAD_ADDRESS;
	*len = want;
	return B_OK;
}

static status_t
evio_net_write(void *cookie, off_t pos, const void *buf, size_t *len)
{
	(void)cookie; (void)pos;
	if (sEvioNetInst < 0)
		return B_BAD_VALUE;
	uint8 frame[2048];
	size_t n = *len;
	if (n < ETHER_HEADER_LENGTH || n > sizeof(frame))
		return B_BAD_VALUE;
	if (user_memcpy(frame, buf, n) != B_OK)
		return B_BAD_ADDRESS;
	int rc = virtio_net_tx_inst(sEvioNetInst, frame, n);
	if (rc < 0)
		return B_IO_ERROR;
	return B_OK;
}

static status_t
evio_net_control(void *cookie, uint32 op, void *buf, size_t len)
{
	(void)cookie;
	switch (op) {
	case ETHER_INIT:
		return B_OK;
	case ETHER_GETADDR: {
		uint8 mac[6];
		if (virtio_net_mac_inst(sEvioNetInst, mac) != 0 ||
		    (mac[0] == 0 && mac[1] == 0 && mac[2] == 0 &&
		     mac[3] == 0 && mac[4] == 0 && mac[5] == 0)) {
			mac[0] = 0x52; mac[1] = 0x54; mac[2] = 0x00;
			mac[3] = 0x12; mac[4] = 0x34; mac[5] = 0x40;
		}
		return user_memcpy(buf, mac, 6);
	}
	case ETHER_NONBLOCK:
	case ETHER_SETPROMISC:
		return B_OK;
	case ETHER_ADDMULTI:
	case ETHER_REMMULTI:
		return B_OK;
	case ETHER_GETFRAMESIZE: {
		uint32 fs = ETHER_MAX_FRAME_SIZE;
		return user_memcpy(buf, &fs, sizeof(fs));
	}
	case ETHER_SET_LINK_STATE_SEM:
		if (user_memcpy(&sEvioNet.link_sem, buf, sizeof(sem_id)) != B_OK)
			return B_BAD_ADDRESS;
		return B_OK;
	case ETHER_GET_LINK_STATE: {
		ether_link_state_t st;
		st.media = IFM_ETHER | IFM_1000_T | IFM_FULL_DUPLEX;
		if (virtio_net_link_up_inst(sEvioNetInst))
			st.media |= IFM_ACTIVE;
		st.quality = 1000;
		st.speed = 1000000000ULL;
		if (user_memcpy(buf, &st, sizeof(st)) != B_OK)
			return B_BAD_ADDRESS;
		return B_OK;
	}
	case ETHER_SEND_NET_BUFFER:
	case ETHER_RECEIVE_NET_BUFFER:
		return B_BAD_DATA; /* use read/write path */
	default:
		return B_BAD_VALUE;
	}
}

static device_hooks sNetHooks = {
	.open = evio_net_open,
	.close = evio_net_close,
	.free = evio_net_free,
	.control = evio_net_control,
	.read = evio_net_read,
	.write = evio_net_write,
};

static int
evio_net_attach(struct BarMap *bars)
{
	if (sEvioNetInst >= 0)
		return 0;
	int inst = virtio_net_alloc_inst();
	if (inst < 0)
		return -1;
	int rc = virtio_net_init_pci_inst(inst, &sHal, bars);
	if (rc != 0) {
		virtio_net_free_inst(inst);
		return -1;
	}
	sEvioNetInst = inst;
	sEvioNet.inst = inst;
	sEvioNet.link_sem = -1;
	uint8 mac[6];
	if (virtio_net_mac_inst(inst, mac) != 0 ||
	    (mac[0] == 0 && mac[1] == 0 && mac[2] == 0 &&
	     mac[3] == 0 && mac[4] == 0 && mac[5] == 0)) {
		mac[0] = 0x52; mac[1] = 0x54; mac[2] = 0x00;
		mac[3] = 0x12; mac[4] = 0x34; mac[5] = 0x40;
	}
	report("virtio-net /dev/net/evio-net mac=%02x:%02x:%02x:%02x:%02x:%02x -> real network device\n",
		mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
	return 0;
}

/* ---- native virtio-snd -> Haiku multi_audio device (/dev/audio/hmulti/evcore/0) ---- */

#define EVSND_MAX_BUFFERS 2
#define EVSND_FRAMES_PER_BUFFER 1024

struct evsnd_stream {
	uint32 num_buffers;
	uint32 num_channels;
	uint32 format;
	uint32 rate;
	uint32 buffer_length;
	void *buffers[EVSND_MAX_BUFFERS];
	area_id area;
	sem_id ready_sem;
	spinlock lock;
	uint32 frames_count;
	uint32 buffer_cycle;
	bigtime_t real_time;
};

struct evsnd_device {
	struct HalTable *hal;
	uint32 stream_id;
	struct evsnd_stream playback;
	bool running;
	thread_id thread;
	uint8 *tmp;
};

static struct evsnd_device sEvSnd;
static bool sEvSndPresent;
static struct HalTable sSndHal;
static struct HalCtx sSndCtx;

static int
evsnd_format_size(uint32 fmt)
{
	switch (fmt) {
	case B_FMT_8BIT_S: return 1;
	case B_FMT_16BIT: return 2;
	case B_FMT_32BIT:
	case B_FMT_FLOAT: return 4;
	default: return 0;
	}
}

static void
evsnd_free_buffers(struct evsnd_stream *st)
{
	if (st->area >= B_OK) {
		delete_area(st->area);
		st->area = -1;
	}
	if (st->ready_sem >= B_OK) {
		delete_sem(st->ready_sem);
		st->ready_sem = -1;
	}
	for (int i = 0; i < EVSND_MAX_BUFFERS; i++)
		st->buffers[i] = NULL;
}

static int
evsnd_alloc_buffers(struct evsnd_stream *st, const char *name)
{
	uint32 sample_size = (uint32)evsnd_format_size(st->format);
	if (sample_size == 0 || st->num_channels == 0 || st->buffer_length == 0)
		return B_BAD_VALUE;
	uint32 buffer_size = st->num_channels * sample_size * st->buffer_length;
	buffer_size = (buffer_size + 127) & ~127u;
	uint32 area_size = buffer_size * st->num_buffers;
	area_size = (area_size + B_PAGE_SIZE - 1) & ~(B_PAGE_SIZE - 1);
	evsnd_free_buffers(st);
	uint8 *buffer = NULL;
	st->area = create_area(name, (void **)&buffer, B_ANY_KERNEL_ADDRESS,
		area_size, B_CONTIGUOUS,
		B_READ_AREA | B_WRITE_AREA | B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA);
	if (st->area < B_OK)
		return (int)st->area;
	for (uint32 i = 0; i < st->num_buffers && i < EVSND_MAX_BUFFERS; i++)
		st->buffers[i] = buffer + i * buffer_size;
	st->ready_sem = create_sem(0, name);
	return st->ready_sem >= B_OK ? B_OK : (int)st->ready_sem;
}

static multi_channel_info sEvSndChannels[] = {
	{ 0, B_MULTI_OUTPUT_CHANNEL, B_CHANNEL_LEFT | B_CHANNEL_STEREO_BUS, 0 },
	{ 1, B_MULTI_OUTPUT_CHANNEL, B_CHANNEL_RIGHT | B_CHANNEL_STEREO_BUS, 0 },
	{ 2, B_MULTI_OUTPUT_BUS, B_CHANNEL_LEFT | B_CHANNEL_STEREO_BUS,
		B_CHANNEL_MINI_JACK_STEREO },
	{ 3, B_MULTI_OUTPUT_BUS, B_CHANNEL_RIGHT | B_CHANNEL_STEREO_BUS,
		B_CHANNEL_MINI_JACK_STEREO },
};

static status_t
evsnd_get_description(multi_description *data)
{
	multi_description d;
	if (user_memcpy(&d, data, sizeof(d)) != B_OK)
		return B_BAD_ADDRESS;
	d.interface_version = B_CURRENT_INTERFACE_VERSION;
	d.interface_minimum = B_CURRENT_INTERFACE_VERSION;
	strcpy(d.friendly_name, "Easy Hypervisor virtio-snd");
	strcpy(d.vendor_info, "Easy Hypervisor");
	d.output_channel_count = 2;
	d.input_channel_count = 0;
	d.output_bus_channel_count = 2;
	d.input_bus_channel_count = 0;
	d.aux_bus_channel_count = 0;
	d.output_rates = B_SR_48000 | B_SR_44100;
	d.input_rates = 0;
	d.min_cvsr_rate = 0;
	d.max_cvsr_rate = 0;
	d.output_formats = B_FMT_16BIT;
	d.input_formats = 0;
	d.lock_sources = B_MULTI_LOCK_INTERNAL;
	d.timecode_sources = 0;
	d.interface_flags = B_MULTI_INTERFACE_PLAYBACK;
	d.start_latency = 30000;
	strcpy(d.control_panel, "");
	uint32 req_channels = d.request_channel_count;
	multi_channel_info *user_channels = d.channels;
	if (user_memcpy(data, &d, sizeof(d)) != B_OK)
		return B_BAD_ADDRESS;
	if ((size_t)req_channels >= B_COUNT_OF(sEvSndChannels)) {
		if (user_memcpy(user_channels, sEvSndChannels,
		    sizeof(sEvSndChannels)) != B_OK)
			return B_BAD_ADDRESS;
	}
	return B_OK;
}

static status_t
evsnd_get_enabled_channels(multi_channel_enable *data)
{
	multi_channel_enable e;
	if (user_memcpy(&e, data, sizeof(e)) != B_OK)
		return B_BAD_ADDRESS;
	uint8 bits[4] = { 0, 0, 0, 0 };
	B_SET_CHANNEL(bits, 0, true);
	B_SET_CHANNEL(bits, 1, true);
	B_SET_CHANNEL(bits, 2, true);
	B_SET_CHANNEL(bits, 3, true);
	if (user_memcpy(e.enable_bits, bits, sizeof(bits)) != B_OK)
		return B_BAD_ADDRESS;
	return B_OK;
}

static status_t
evsnd_set_global_format(struct evsnd_device *dev, multi_format_info *data)
{
	multi_format_info info;
	if (user_memcpy(&info, data, sizeof(info)) != B_OK)
		return B_BAD_ADDRESS;
	dev->playback.format = info.output.format;
	dev->playback.rate = info.output.rate;
	return B_OK;
}

static status_t
evsnd_get_global_format(struct evsnd_device *dev, multi_format_info *data)
{
	multi_format_info info;
	if (user_memcpy(&info, data, sizeof(info)) != B_OK)
		return B_BAD_ADDRESS;
	info.output_latency = 30000;
	info.input_latency = 0;
	info.timecode_kind = 0;
	info.output.format = dev->playback.format;
	info.output.rate = dev->playback.rate;
	info.input.format = 0;
	info.input.rate = 0;
	return user_memcpy(data, &info, sizeof(info));
}

static int32
evsnd_make_group(multi_mix_control *m, int32 idx, int32 parent, const char *name)
{
	m->id = 1024 + idx;
	m->parent = parent;
	m->flags = B_MULTI_MIX_GROUP;
	m->master = 0;
	m->string = S_null;
	strcpy(m->name, name);
	return m->id;
}

static status_t
evsnd_list_mix_controls(multi_mix_control_info *data)
{
	multi_mix_control_info info;
	if (user_memcpy(&info, data, sizeof(info)) != B_OK)
		return B_BAD_ADDRESS;
	if (info.control_count < 2)
		return B_BAD_VALUE;
	multi_mix_control c[2];
	memset(c, 0, sizeof(c));
	evsnd_make_group(&c[0], 0, 0, "Playback");
	evsnd_make_group(&c[1], 1, 0, "Master");
	if (user_memcpy(info.controls, c, sizeof(c)) != B_OK)
		return B_BAD_ADDRESS;
	info.control_count = 2;
	return user_memcpy(data, &info, sizeof(info));
}

static status_t
evsnd_get_buffers(struct evsnd_device *dev, multi_buffer_list *data)
{
	multi_buffer_list l;
	if (user_memcpy(&l, data, sizeof(l)) != B_OK)
		return B_BAD_ADDRESS;
	if (l.request_playback_buffers > EVSND_MAX_BUFFERS
		|| l.request_playback_buffers < 2)
		l.request_playback_buffers = EVSND_MAX_BUFFERS;
	if (l.request_playback_channels <= 0)
		l.request_playback_channels = 2;
	if (l.request_playback_buffer_size == 0)
		l.request_playback_buffer_size = EVSND_FRAMES_PER_BUFFER;
	dev->playback.num_buffers = (uint32)l.request_playback_buffers;
	dev->playback.num_channels = (uint32)l.request_playback_channels;
	dev->playback.buffer_length = l.request_playback_buffer_size;
	status_t rc = evsnd_alloc_buffers(&dev->playback, "evsnd playback");
	if (rc != B_OK)
		return rc;
	uint32 sample_size = (uint32)evsnd_format_size(dev->playback.format);
	l.flags = B_MULTI_BUFFER_PLAYBACK;
	l.return_playback_buffers = (int32)dev->playback.num_buffers;
	l.return_playback_channels = (int32)dev->playback.num_channels;
	l.return_playback_buffer_size = dev->playback.buffer_length;
	for (int32 b = 0; b < l.return_playback_buffers; b++) {
		buffer_desc descs[2];
		for (int32 c = 0; c < l.return_playback_channels && c < 2; c++) {
			descs[c].base = (char *)dev->playback.buffers[b]
				+ sample_size * c;
			descs[c].stride = sample_size
				* (uint32)l.return_playback_channels;
		}
		buffer_desc *user_buf = NULL;
		if (user_memcpy(&user_buf, &l.playback_buffers[b],
		    sizeof(user_buf)) != B_OK)
			return B_BAD_ADDRESS;
		if (user_memcpy(user_buf, descs,
		    sizeof(buffer_desc) * l.return_playback_channels) != B_OK)
			return B_BAD_ADDRESS;
	}
	l.return_record_buffers = 0;
	l.return_record_channels = 0;
	l.return_record_buffer_size = 0;
	return user_memcpy(data, &l, sizeof(l));
}

static status_t
evsnd_buffer_exchange(struct evsnd_device *dev, multi_buffer_info *data)
{
	multi_buffer_info info;
	if (user_memcpy(&info, data, sizeof(info)) != B_OK)
		return B_BAD_ADDRESS;
	uint32 frames = dev->playback.buffer_length ? dev->playback.buffer_length
		: EVSND_FRAMES_PER_BUFFER;
	uint32 num_buffers = dev->playback.num_buffers ? dev->playback.num_buffers
		: EVSND_MAX_BUFFERS;
	uint32 rate = dev->playback.rate == B_SR_44100 ? 44100 : 48000;
	uint32 cur = dev->playback.buffer_cycle % num_buffers;
	void *buf = dev->playback.buffers[cur];
	uint32 ch = dev->playback.num_channels ? dev->playback.num_channels : 2;
	uint32 ss = (uint32)evsnd_format_size(dev->playback.format);
	if (ss == 0)
		ss = 2;
	uint32 bytes = frames * ch * ss;
	if (bytes > 32768)
		bytes = 32768;
	/* Copy the client's period through user_memcpy (the area is mapped
	 * user+system, so direct kernel access would trip SMAP) into the shim's
	 * staging buffer. */
	if (buf != NULL && dev->tmp != NULL)
		(void)user_memcpy(dev->tmp, buf, bytes);
	dev->playback.real_time = system_time();
	dev->playback.frames_count += frames;
	dev->playback.buffer_cycle = (cur + 1) % num_buffers;
	info.playback_buffer_cycle = (int32)dev->playback.buffer_cycle;
	info.played_real_time = dev->playback.real_time;
	info.played_frames_count = dev->playback.frames_count;
	info.record_buffer_cycle = 0;
	info.recorded_real_time = 0;
	info.recorded_frames_count = 0;
	status_t rc = user_memcpy(data, &info, sizeof(info));
	snooze((bigtime_t)((uint64)frames * 1000000ULL / rate));
	return rc;
}

static status_t
evsnd_buffer_force_stop(struct evsnd_device *dev)
{
	(void)virtio_snd_pcm_start_inst(0, dev->stream_id, 0);
	return B_OK;
}

static status_t
evsnd_open(const char *name, uint32 flags, void **cookie)
{
	(void)name; (void)flags;
	if (!sEvSndPresent)
		return B_ENTRY_NOT_FOUND;
	*cookie = &sEvSnd;
	return B_OK;
}

static status_t
evsnd_close(void *cookie)
{
	struct evsnd_device *dev = (struct evsnd_device *)cookie;
	if (dev != NULL)
		evsnd_free_buffers(&dev->playback);
	return B_OK;
}

static status_t
evsnd_free(void *cookie)
{
	(void)cookie;
	return B_OK;
}

static status_t
evsnd_read(void *cookie, off_t pos, void *buf, size_t *len)
{
	(void)cookie; (void)pos; (void)buf;
	*len = 0;
	return B_IO_ERROR;
}

static status_t
evsnd_write(void *cookie, off_t pos, const void *buf, size_t *len)
{
	(void)cookie; (void)pos; (void)buf;
	*len = 0;
	return B_IO_ERROR;
}

static status_t
evsnd_control(void *cookie, uint32 op, void *arg, size_t len)
{
	struct evsnd_device *dev = (struct evsnd_device *)cookie;
	(void)len;
	if (dev == NULL)
		return B_BAD_VALUE;
	switch (op) {
	case B_MULTI_GET_DESCRIPTION:
		return evsnd_get_description((multi_description *)arg);
	case B_MULTI_GET_ENABLED_CHANNELS:
		return evsnd_get_enabled_channels((multi_channel_enable *)arg);
	case B_MULTI_SET_ENABLED_CHANNELS:
		return B_OK;
	case B_MULTI_GET_GLOBAL_FORMAT:
		return evsnd_get_global_format(dev, (multi_format_info *)arg);
	case B_MULTI_SET_GLOBAL_FORMAT:
		return evsnd_set_global_format(dev, (multi_format_info *)arg);
	case B_MULTI_GET_BUFFERS:
		return evsnd_get_buffers(dev, (multi_buffer_list *)arg);
	case B_MULTI_LIST_MIX_CONTROLS:
		return evsnd_list_mix_controls((multi_mix_control_info *)arg);
	case B_MULTI_BUFFER_EXCHANGE:
		return evsnd_buffer_exchange(dev, (multi_buffer_info *)arg);
	case B_MULTI_BUFFER_FORCE_STOP:
		return evsnd_buffer_force_stop(dev);
	case B_MULTI_GET_EVENT_INFO:
	case B_MULTI_SET_EVENT_INFO:
	case B_MULTI_GET_EVENT:
	case B_MULTI_GET_CHANNEL_FORMATS:
	case B_MULTI_SET_CHANNEL_FORMATS:
	case B_MULTI_GET_MIX:
	case B_MULTI_SET_MIX:
	case B_MULTI_LIST_MIX_CHANNELS:
	case B_MULTI_LIST_MIX_CONNECTIONS:
	case B_MULTI_SET_BUFFERS:
	case B_MULTI_SET_START_TIME:
		return B_OK;
	default:
		return B_BAD_VALUE;
	}
}

static device_hooks sSndHooks = {
	.open = evsnd_open,
	.close = evsnd_close,
	.free = evsnd_free,
	.control = evsnd_control,
	.read = evsnd_read,
	.write = evsnd_write,
};

static int
evsnd_attach(struct BarMap *bars)
{
	struct EvSndTest r;
	memset(&r, 0, sizeof(r));
	r.init_rc = virtio_snd_init_pci_inst(0, &sHal, bars);
	if (r.init_rc != 0) {
		report("snd init=%d -> SND_TEST FAIL\n", r.init_rc);
		return -1;
	}
	r.feats = virtio_snd_features_inst(0);
	virtio_snd_counts_inst(0, &r.jacks, &r.streams, &r.chmaps, &r.controls);
	uint32_t found_stream = 0xffffffffu;
	for (uint32_t i = 0; i < r.streams && i < 8; i++) {
		uint8_t dir = 0;
		if (virtio_snd_pcm_info_inst(0, i, &dir, &r.pcm_features, &r.formats,
		    &r.rates, &r.chmin, &r.chmax) == 0 && dir == 0) {
			found_stream = i;
			r.direction = dir;
			r.info_rc = 0;
			break;
		}
	}
	int ssetup = -1, sstart = -1, splay = -1;
	if (found_stream != 0xffffffffu) {
		ssetup = virtio_snd_pcm_setup_inst(0, found_stream, 32768, 1920, 2, 5, 7);
		if (ssetup == 0) {
			sstart = virtio_snd_pcm_start_inst(0, found_stream, 1);
			splay = virtio_snd_play_silence_inst(0, found_stream, 256);
		}
	}
	r.setup_rc = ssetup; r.start_rc = sstart; r.play_rc = splay;
	r.pass = (found_stream != 0xffffffffu && ssetup == 0 && sstart == 0 && splay == 0);
	report("snd streams=%u dir=%u setup=%d play=%d -> SND_TEST %s\n",
		r.streams, r.direction, r.setup_rc, r.play_rc,
		r.pass ? "PASS" : "FAIL");
	if (!r.pass) {
		virtio_snd_shutdown_inst(0);
		return -1;
	}
	/* Reset and re-arm the stream for the multi_audio device: the selftest
	 * uses a 1920-byte period and leaves the stream started; QEMU needs a
	 * stop/release + fresh device instance before a playback session. */
	(void)virtio_snd_pcm_start_inst(0, found_stream, 0);
	(void)virtio_snd_pcm_release_inst(0, found_stream);
	virtio_snd_shutdown_inst(0);
	if (virtio_snd_init_pci_inst(0, &sHal, bars) != 0)
		return -1;
	if (virtio_snd_pcm_setup_inst(0, found_stream, 32768, 1024, 2, 5, 7) != 0)
		return -1;
	if (virtio_snd_pcm_start_inst(0, found_stream, 1) != 0)
		return -1;
	/* Prime the virtio-snd tx queue with a few non-silent periods so the QEMU
	 * audiostream has real PCM to drain (the kernel add-on has no IRQ path
	 * into the core's synchronous tx completion, so the device pre-fills the
	 * ring once at attach; multi_audio exchange then reports playback
	 * progress to the client). */
	{
		int16 *tb = (int16 *)malloc(1024);
		if (tb != NULL) {
			uint32 phase = 0;
			for (int k = 0; k < 8; k++) {
				for (int f = 0; f < 256; f++) {
					/* stereo S16LE 48 kHz triangle at 440 Hz
					 * (48000/440 = 109.09 frames per cycle) */
					uint32 p = phase % 109;
					int16 v = (int16)((p < 54 ? (int32)p * 1213 - 32768
						: (int32)(108 - p) * 1213 - 32768));
					tb[f * 2] = v;
					tb[f * 2 + 1] = v;
					phase++;
				}
				(void)virtio_snd_pcm_write_inst(0, found_stream, (const uint8 *)tb, 1024);
			}
			free(tb);
		}
	}
	memset(&sEvSnd, 0, sizeof(sEvSnd));
	sSndCtx = sCtx;
	sSndHal = sHal;
	sSndHal.ctx = &sSndCtx;
	sEvSnd.hal = &sSndHal;
	sEvSnd.stream_id = found_stream;
	sEvSnd.thread = -1;
	sEvSnd.running = true;
	sEvSnd.playback.format = B_FMT_16BIT;
	sEvSnd.playback.rate = B_SR_48000;
	sEvSnd.playback.num_channels = 2;
	sEvSnd.playback.buffer_length = EVSND_FRAMES_PER_BUFFER;
	sEvSnd.playback.area = -1;
	sEvSnd.playback.ready_sem = -1;
	sEvSnd.tmp = (uint8 *)malloc(32768);
	if (sEvSnd.tmp == NULL)
		return -1;
	sEvSndPresent = true;
	report("virtio-snd registered as native Haiku multi_audio device (/dev/audio/hmulti/evcore/0)\n");
	return 0;
}

/* ---- legacy driver hooks ---- */

static void run_all(void);

static status_t
evcore_open(const char *name, uint32 flags, void **cookie)
{
	(void)name;
	(void)flags;
	*cookie = NULL;
	return B_OK;
}

static status_t
evcore_close(void *cookie)
{
	(void)cookie;
	return B_OK;
}

static status_t
evcore_free(void *cookie)
{
	(void)cookie;
	return B_OK;
}

static status_t
evcore_read(void *cookie, off_t position, void *buffer, size_t *numBytes)
{
	(void)cookie;
	size_t len = *numBytes;
	if (position < 0)
		return B_BAD_VALUE;
	if ((size_t)position >= sReportLen) {
		*numBytes = 0;
		return B_OK;
	}
	if (position + len > sReportLen)
		len = sReportLen - (size_t)position;
	/* the buffer is a user address: use user_memcpy(), not memcpy() */
	if (user_memcpy(buffer, sReport + position, len) != B_OK)
		return B_BAD_ADDRESS;
	*numBytes = len;
	return B_OK;
}

static status_t
evcore_write(void *cookie, off_t position, const void *data, size_t *numBytes)
{
	(void)cookie;
	(void)position;
	(void)data;
	*numBytes = 0;
	return B_OK;
}

static status_t
evcore_control(void *cookie, uint32 op, void *buffer, size_t length)
{
	(void)cookie;
	(void)buffer;
	(void)length;
	if (op == EVCORE_CONTROL_RERUN) {
		run_all();
		return B_OK;
	}
	return B_UNSUPPORTED;
}

static device_hooks sHooks = {
	.open = evcore_open,
	.close = evcore_close,
	.free = evcore_free,
	.control = evcore_control,
	.read = evcore_read,
	.write = evcore_write,
};

int32 api_version = B_CUR_DRIVER_API_VERSION;
int _gSharedObjectHaikuVersion = B_HAIKU_VERSION;
int _gSharedObjectHaikuABI = B_HAIKU_ABI;

status_t
init_driver(void)
{
	sDeviceNames[0] = EVCORE_DEVICE_NAME;
	sDeviceNames[1] = NULL;
	if (get_module(B_PCI_MODULE_NAME, (module_info **)&sPci) != B_OK) {
		dprintf("evcore: cannot get pci module\n");
		return B_ERROR;
	}
	run_all();
	return B_OK;
}

void
uninit_driver(void)
{
	if (sPci != NULL) {
		put_module(B_PCI_MODULE_NAME);
		sPci = NULL;
	}
}

const char **
publish_devices(void)
{
	int n = 1;
	sDeviceNames[0] = EVCORE_DEVICE_NAME;
	if (sEvioNetInst >= 0)
		sDeviceNames[n++] = "net/evio-net";
	if (sEvSndPresent)
		sDeviceNames[n++] = "audio/hmulti/evcore/0";
	for (int i = 0; i < sBlkCount; i++)
		sDeviceNames[n++] = sBlkNames[i];
	sDeviceNames[n] = NULL;
	return sDeviceNames;
}

device_hooks *
find_device(const char *name)
{
	if (strcmp(name, EVCORE_DEVICE_NAME) == 0)
		return &sHooks;
	if (sEvioNetInst >= 0 && strcmp(name, "net/evio-net") == 0)
		return &sNetHooks;
	if (sEvSndPresent && strcmp(name, "audio/hmulti/evcore/0") == 0)
		return &sSndHooks;
	if (evio_blk_index(name) >= 0)
		return &sBlkHooks;
	return NULL;
}

