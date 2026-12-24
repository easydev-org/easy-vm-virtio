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

extern void *malloc(size_t);
extern void free(void *);

#define EVCORE_DEVICE_NAME	"evcore"
#define EVCORE_CONTROL_RERUN	0x1000

static const char *sDeviceNames[] = { EVCORE_DEVICE_NAME, NULL };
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
};

static struct BarMap sSerialBars;
static struct HalTable sSerialHal;
static volatile bool sSerialActive;
static int sSerialPort = -1;

static status_t
evcore_rpc_thread(void *arg)
{
	(void)arg;
	while (sSerialActive) {
		virtio_serial_poll();
		virtio_rpc_poll();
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

	uint32 type = info->device_id - 0x1040;
	if (type == 3 && sSerialActive) {
		report("serial already serving EVRP on port %d\n", sSerialPort);
		return;
	}
	if (type == 1) {
		struct EvNetTest r;
		ev_net_selftest(&sHal, &bars, &r);
		report("net feats=0x%llx mac=%02x:%02x:%02x:%02x:%02x:%02x link=%d tx=%d rx=%d -> NET_TEST %s\n",
			(unsigned long long)r.feats, r.mac[0], r.mac[1], r.mac[2], r.mac[3],
			r.mac[4], r.mac[5], r.link_up, r.tx_rc, r.rx_rc,
			r.pass ? "PASS" : "FAIL");
	} else if (type == 2) {
		struct EvBlkTest r;
		ev_blk_selftest(&sHal, &bars, "BLK-WRITE-TEST-HAIKU-OS!", &r);
		report("blk cap=%llu blksize=%u feats=0x%llx read0=%d write=%d flush=%d readback=%d data=%s -> BLK_TEST %s\n",
			(unsigned long long)r.cap, r.blksize, (unsigned long long)r.feats,
			r.rn, r.wn, r.fl, r.rn2, r.data, r.pass ? "PASS" : "FAIL");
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
	} else if (type == 5) {
		struct EvBalloonTest r;
		ev_balloon_selftest(&sHal, &bars, &r);
		report("balloon feats=0x%llx num=%u inf=%d actual_inf=%u def=%d actual_def=%u -> BALLOON_TEST %s\n",
			(unsigned long long)r.feats, r.num_pages, r.inf_rc,
			r.actual_after_inf, r.def_rc, r.actual_after_def,
			r.pass ? "PASS" : "FAIL");
	} else if (type == 18) {
		struct EvInputTest r;
		ev_input_selftest(&sHal, &bars, &r);
		report("input name=\"%s\" has_key=%d feats=0x%llx -> INPUT_TEST %s\n",
			r.name, r.has_key, (unsigned long long)r.feats,
			r.pass ? "PASS" : "FAIL");
	} else if (type == 9) {
		struct EvP9Test r;
		ev_p9_selftest(&sHal, &bars, &r);
		report("p9 tag=%s ver=%d attach=%d read=%d data=%.31s -> P9_TEST %s\n",
			r.tag, r.ver_rc, r.attach_rc, r.read_rc, r.data,
			r.pass ? "PASS" : "FAIL");
	} else if (type == 8) {
		struct EvScsiTest r;
		ev_scsi_selftest(&sHal, &bars, "SCSI-WRITE-TEST-HAIKU", &r);
		report("scsi tur=%d inq=%d cap=%d lba=%u bs=%u wr=%d rd=%d data=%.24s -> SCSI_TEST %s\n",
			r.tur_rc, r.inq_rc, r.cap_rc, r.last_lba, r.block_len,
			r.write_rc, r.read_rc, r.data, r.pass ? "PASS" : "FAIL");
	} else if (type == 16) {
		struct EvGpuTest r;
		ev_gpu_selftest(&sHal, &bars, &r);
		report("gpu disp=%ux%u fb=%ux%u flush=%d -> GPU_TEST %s\n",
			r.disp_w, r.disp_h, r.width, r.height, r.flush_rc,
			r.pass ? "PASS" : "FAIL");
	} else if (type == 25) {
		struct EvSndTest r;
		ev_snd_selftest(&sHal, &bars, &r);
		report("snd streams=%u dir=%u setup=%d play=%d -> SND_TEST %s\n",
			r.streams, r.direction, r.setup_rc, r.play_rc,
			r.pass ? "PASS" : "FAIL");
	} else if (type == 19) {
		struct EvVsockTest r;
		ev_vsock_selftest(&sHal, &bars, &r);
		report("vsock cid=%llu state=%d send=%d recv=%d data=%.32s -> VSOCK_TEST %s\n",
			(unsigned long long)r.guest_cid, r.state, r.send_rc, r.recv_rc,
			r.data, r.pass ? "PASS" : "FAIL");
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
	for (long index = 0;; index++) {
		pci_info info;
		memset(&info, 0, sizeof(info));
		if (sPci->get_nth_pci_info(index, &info) != B_OK)
			break;
		if (info.vendor_id != 0x1af4 || info.device_id < 0x1040
			|| info.device_id > 0x107f)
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

/* ---- legacy driver hooks ---- */

static void run_all(void);

static status_t
evcore_open(const char *name, uint32 flags, void **cookie)
{
	(void)name;
	(void)flags;
	*cookie = NULL;
	/* Re-scan on open so hot-plugged virtio devices are included in the report. */
	run_all();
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
	return sDeviceNames;
}

device_hooks *
find_device(const char *name)
{
	if (strcmp(name, EVCORE_DEVICE_NAME) == 0)
		return &sHooks;
	return NULL;
}
