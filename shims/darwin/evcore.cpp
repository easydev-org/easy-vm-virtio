/*
 * IOKit kext shim (`org.easydev.evcore`) for the portable Rust virtio core on
 * Darwin / PureDarwin.
 *
 * An IOService bound to `IOPCIDevice` (IOKitPersonalities IOPCIPrimaryMatch
 * `1af4:1040..107f`). It implements the C `HalTable` on top of IOKit kernel
 * primitives:
 *   - PCI config space: IOPCIDevice::configRead8/16/32 + configWrite8/16/32
 *   - BAR MMIO: IOPCIDevice::getDeviceMemoryWithRegister(...)->map() with a
 *     BAR-size probe + IOMemoryDescriptor::withPhysicalAddress() fallback
 *   - DMA: IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task,
 *     kIODirectionInOut | kIOMemoryPhysicallyContiguous, ...) +
 *     getPhysicalAddress()
 *   - time: clock_get_uptime() / IODelay()
 *
 * On start() every matched device runs the shared Rust core self-test
 * (virtio_blk/rng/balloon/net/serial_init_pci + ev_*_selftest) and logs the
 * result with IOLog().
 */
#include <IOKit/IOService.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/network/IONetworkMedium.h>
#include <IOKit/network/IOOutputQueue.h>
#include <IOKit/storage/IOStorage.h>
#include <IOKit/storage/IOStorageProtocolCharacteristics.h>
#include <libkern/OSByteOrder.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/pci/IOPCIDevice.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#include <IOKit/hidsystem/IOHIKeyboard.h>
#include <IOKit/hidsystem/IOHIDShared.h>
#include <IOKit/hidsystem/IOHIDParameter.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <sys/vnode.h>
#include <sys/types.h>
#include <sys/uio.h>
#include <sys/kauth.h>
#include <sys/proc.h>
#include <sys/fcntl.h>
#include <sys/dirent.h>
extern "C" int write_random(void *buffer, unsigned int numBytes);
extern "C" {
#include <sys/kpi_mbuf.h>
}
#include <mach/kmod.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "evcore.h"
#include "ev_input_map.h"
#include "PDHIDKeyboardMap.h"
#ifndef EVCORE_NO_GPU
#include <IOKit/graphics/PDDisplayModes.h>
#endif

extern "C" {
#include "evcore_abi.h"
}

static IOLock *ev_report_lock;

#define super IOService
OSDefineMetaClassAndStructors(Evcore, IOService)


struct EvDmaAlloc {
	IOBufferMemoryDescriptor *desc;
	void *virt;
	IOPhysicalAddress phys;
	size_t len;
};

struct EvHalCtx {
	IOPCIDevice *pci;
	IOMemoryMap *maps[6];
	bool is64[6];
	struct HalTable hal;
	IORecursiveLock *lock;
};

static struct BarMap sEvBars;
static struct HalTable sEvHal;
static EvHalCtx *sEvCtx;
static IORecursiveLock *sCoreLock;
static IORecursiveLock *sDmaLock;
static IORecursiveLock *sRpcStartLock;
static IOPCIDevice *sCurPci;
/* Nested device entry: an RPC-triggered VFS read re-enters EvioBlkDriver::readWrite
 * while the outer evio RPC poll holds the core lock and has its own HAL ctx.
 * Save/restore sCurPci instead of clearing to NULL, or the next fallback PCI
 * config access dereferences NULL. */
static inline IOPCIDevice *ev_pci_push(IOPCIDevice *p) { IOPCIDevice *old = sCurPci; sCurPci = p; return old; }
static inline void ev_pci_pop(IOPCIDevice *old) { sCurPci = old; }
/* The Darwin prelinked kernel gives evcore a fixed 0x214000-byte slot; the GPU build's
 * mapped __DATA would exceed it by 0x3000 with 512 slots. 128 entries is plenty for the
 * ~8 devices + selftests (each uses a handful of DMA buffers). */
static EvDmaAlloc sGdma[128];
static int sGndma;
static void *sDummyCtx = (void *)0x45564331;

#ifdef EVCORE_NO_RPC
#define sRpcActive sRpcActiveDisabled
#endif
static bool sRpcActive;
static bool sRpcThreadStarted;
static IOPCIDevice *sSerialPci;
#ifndef EVCORE_NO_GPU
static EvioGpu *sGpu;
#endif
static bool sEvioRpc;
#ifndef EVCORE_NO_RPC
extern struct FileOpsTable sRpcOps;
static void evcore_rpc_thread(void *arg, wait_result_t);
#endif
static void ev_hal_init(void);

/* Allocate the report lock before any Evcore instance can start. */
__attribute__((constructor)) static void evcore_ctor(void)
{
	ev_report_lock = IOLockAlloc();
	sCoreLock = IORecursiveLockAlloc();
	sDmaLock = IORecursiveLockAlloc();
	sRpcStartLock = IORecursiveLockAlloc();
	ev_hal_init();
}

static uint8_t ev_mmio8(void *c, size_t a) { (void)c; return *(volatile uint8_t *)a; }
static void ev_mmio_w8(void *c, size_t a, uint8_t v) { (void)c; *(volatile uint8_t *)a = v; }
static uint16_t ev_mmio16(void *c, size_t a) { (void)c; return *(volatile uint16_t *)a; }
static void ev_mmio_w16(void *c, size_t a, uint16_t v) { (void)c; *(volatile uint16_t *)a = v; }
static uint32_t ev_mmio32(void *c, size_t a) { (void)c; return *(volatile uint32_t *)a; }
static void ev_mmio_w32(void *c, size_t a, uint32_t v) { (void)c; *(volatile uint32_t *)a = v; }

static uint32_t ev_pci_r(void *cookie, uint16_t off, uint8_t len)
{
	IOPCIDevice *pci = NULL;
	if (cookie != NULL && cookie != sDummyCtx)
		pci = ((EvHalCtx *)cookie)->pci;
	if (pci == NULL)
		pci = sCurPci;
	switch (len) {
	case 1:
		return pci->configRead8((UInt8)off);
	case 2:
		return pci->configRead16((UInt8)off);
	default:
		return pci->configRead32((UInt8)off);
	}
}

static void ev_pci_w(void *cookie, uint16_t off, uint8_t len, uint32_t val)
{
	IOPCIDevice *pci = NULL;
	if (cookie != NULL && cookie != sDummyCtx)
		pci = ((EvHalCtx *)cookie)->pci;
	if (pci == NULL)
		pci = sCurPci;
	switch (len) {
	case 1:
		pci->configWrite8((UInt8)off, (UInt8)val);
		break;
	case 2:
		pci->configWrite16((UInt8)off, (UInt16)val);
		break;
	default:
		pci->configWrite32((UInt8)off, val);
		break;
	}
}

static int ev_dma_alloc(void *cookie, size_t len, size_t align, struct DmaBuf *out)
{
	(void)cookie;
	(void)align;
	IORecursiveLockLock(sDmaLock);
	if (sGndma >= 512) {
		IORecursiveLockUnlock(sDmaLock);
		return 0;
	}
	size_t size = (len + PAGE_SIZE - 1) & ~(size_t)(PAGE_SIZE - 1);
	IOBufferMemoryDescriptor *desc = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
		kernel_task, kIODirectionInOut | kIOMemoryPhysicallyContiguous,
		( mach_vm_size_t)size, 0xFFFFFFFFULL);
	if (!desc) {
		IORecursiveLockUnlock(sDmaLock);
		return 0;
	}
	IOPhysicalAddress phys = desc->getPhysicalAddress();
	void *virt = desc->getBytesNoCopy();
	if (!virt || !phys) {
		desc->release();
		IORecursiveLockUnlock(sDmaLock);
		return 0;
	}
	memset(virt, 0, size);
	EvDmaAlloc *a = &sGdma[sGndma++];
	a->desc = desc;
	a->virt = virt;
	a->phys = phys;
	a->len = size;
	out->virt = (uint8_t *)virt;
	out->dma = (uint64_t)phys;
	out->len = size;
	IORecursiveLockUnlock(sDmaLock);
	return 1;
}

static void ev_dma_free(void *cookie, const struct DmaBuf *buf)
{
	(void)cookie;
	IORecursiveLockLock(sDmaLock);
	for (int i = 0; i < sGndma; i++) {
		EvDmaAlloc *a = &sGdma[i];
		if (a->virt == buf->virt) {
			EvDmaAlloc tmp = *a;
			for (int j = i; j + 1 < sGndma; j++)
				sGdma[j] = sGdma[j + 1];
			sGndma--;
			if (tmp.desc)
				tmp.desc->release();
			break;
		}
	}
	IORecursiveLockUnlock(sDmaLock);
}

static void ev_dma_sync(void *cookie, const struct DmaBuf *buf)
{
	(void)cookie;
	(void)buf;
}

static uint64_t ev_now_us(void *cookie)
{
	(void)cookie;
	uint64_t t = 0;
	clock_get_uptime(&t);
	return (uint64_t)(t / 1000000ULL);
}

static void ev_delay_us(void *cookie, uint32_t us)
{
	(void)cookie;
	/* The synchronous blk / evio poll loops call delay_us(50) between polls while
	 * holding the core lock.  IODelay() busy-waits and on PureDarwin does not
	 * actually delay for small values, so the poll loop burns its 5M-iteration
	 * budget in microseconds and times out before the host completes the I/O.
	 * Yield the CPU for these >= 50us poll intervals instead. */
	if (us >= 50)
		IOSleep(1);
	else
		IODelay(us);
}

static size_t ev_page_size(void *cookie)
{
	(void)cookie;
	return PAGE_SIZE;
}

static void ev_log(void *cookie, uint8_t level, const uint8_t *msg, size_t len)
{
	(void)cookie;
	char buf[256];
	size_t n = len < sizeof(buf) - 1 ? len : sizeof(buf) - 1;
	memcpy(buf, msg, n);
	buf[n] = 0;
	IOLog("evcore[%u]: %s", (unsigned)level, buf);
}

static void ev_hal_init_ctx(EvHalCtx *c)
{
	memset(&c->hal, 0, sizeof(c->hal));
	c->hal.ctx = c;
	c->hal.mmio_read8 = ev_mmio8;
	c->hal.mmio_write8 = ev_mmio_w8;
	c->hal.mmio_read16 = ev_mmio16;
	c->hal.mmio_write16 = ev_mmio_w16;
	c->hal.mmio_read32 = ev_mmio32;
	c->hal.mmio_write32 = ev_mmio_w32;
	c->hal.pci_read_config = ev_pci_r;
	c->hal.pci_write_config = ev_pci_w;
	c->hal.dma_alloc = ev_dma_alloc;
	c->hal.dma_free = ev_dma_free;
	c->hal.dma_sync_for_device = ev_dma_sync;
	c->hal.dma_sync_for_cpu = ev_dma_sync;
	c->hal.now_us = ev_now_us;
	c->hal.delay_us = ev_delay_us;
	c->hal.page_size = ev_page_size;
	c->hal.log = ev_log;
}

static void ev_hal_init(void)
{
	struct HalTable *hal = &sEvHal;
	memset(hal, 0, sizeof(*hal));
	hal->ctx = sDummyCtx;
	hal->mmio_read8 = ev_mmio8;
	hal->mmio_write8 = ev_mmio_w8;
	hal->mmio_read16 = ev_mmio16;
	hal->mmio_write16 = ev_mmio_w16;
	hal->mmio_read32 = ev_mmio32;
	hal->mmio_write32 = ev_mmio_w32;
	hal->pci_read_config = ev_pci_r;
	hal->pci_write_config = ev_pci_w;
	hal->dma_alloc = ev_dma_alloc;
	hal->dma_free = ev_dma_free;
	hal->dma_sync_for_device = ev_dma_sync;
	hal->dma_sync_for_cpu = ev_dma_sync;
	hal->now_us = ev_now_us;
	hal->delay_us = ev_delay_us;
	hal->page_size = ev_page_size;
	hal->log = ev_log;
}

/* Plain-text COM1 mirror of the report (0x3F8), so a headless test can read
 * the self-test result from the QEMU serial log without logging in. */
static void ev_com1_write_unlocked(const char *p, size_t n)
{
	for (size_t i = 0; i < n; i++) {
		int guard = 100000;
		unsigned char lsr;
		unsigned short port;

		do {
			port = 0x3fd;
			__asm__ volatile("inb %%dx, %%al" : "=a"(lsr) : "d"(port));
		} while ((lsr & 0x20) == 0 && --guard > 0);
		port = 0x3f8;
		__asm__ volatile("outb %%al, %%dx" : : "a"((unsigned char)p[i]), "d"(port));
	}
}

static void ev_com1_write(const char *p, size_t n)
{
	if (ev_report_lock)
		IOLockLock(ev_report_lock);
	ev_com1_write_unlocked(p, n);
	if (ev_report_lock)
		IOLockUnlock(ev_report_lock);
}

static void ev_report(const char *fmt, ...)
{
	va_list ap;
	char buf[512];
	int n;

	va_start(ap, fmt);
	vsnprintf(buf, sizeof(buf), fmt, ap);
	va_end(ap);
	IOLog("evcore: %s", buf);
	n = (int)strlen(buf);
	if (n > 0)
		ev_com1_write(buf, (size_t)n);
}

static bool read_bar_size(IOPCIDevice *pci, UInt8 reg, uint64_t *outSize, bool *is64)
{
	uint32_t lo = pci->configRead32(reg);
	if (lo & 1)
		return false;
	*is64 = ((lo & 6) == 4);
	uint32_t hi = 0;
	if (*is64)
		hi = pci->configRead32((UInt8)(reg + 4));
	UInt16 savedCmd = pci->configRead16(kIOPCIConfigCommand);
	pci->configWrite16(kIOPCIConfigCommand, (UInt16)(savedCmd & ~3));
	pci->configWrite32(reg, 0xffffffffU);
	if (*is64)
		pci->configWrite32((UInt8)(reg + 4), 0xffffffffU);
	uint32_t maskLo = pci->configRead32(reg) & ~0xfU;
	uint32_t maskHi = *is64 ? pci->configRead32((UInt8)(reg + 4)) : 0xffffffffU;
	pci->configWrite32(reg, lo);
	if (*is64)
		pci->configWrite32((UInt8)(reg + 4), hi);
	pci->configWrite16(kIOPCIConfigCommand, savedCmd);
	uint64_t mask = maskLo;
	if (*is64)
		mask |= ((uint64_t)maskHi << 32);
	if (mask == 0 || (mask & 0xf) != 0)
		return false;
	*outSize = (~mask) + 1;
	return *outSize >= PAGE_SIZE && *outSize <= 0x10000000ULL;
}

static int ev_map_bars(EvHalCtx *c, struct BarMap *bars)
{
	IOPCIDevice *pci = c->pci;
	for (int i = 0; i < 6; i++) {
		UInt8 reg = (UInt8)(kIOPCIConfigBaseAddress0 + i * 4);
		IODeviceMemory *dm = pci->getDeviceMemoryWithRegister(reg);
		IOMemoryMap *map = NULL;
		bool is64 = false;
		if (dm && dm->getLength() >= PAGE_SIZE)
			map = dm->map(kIOMapAnywhere);
		uint64_t size = 0;
		if (!map && read_bar_size(pci, reg, &size, &is64)) {
			uint64_t base = pci->configRead32(reg) & ~0xfULL;
			if (is64)
				base |= ((uint64_t)pci->configRead32((UInt8)(reg + 4)) << 32);
			IOMemoryDescriptor *desc = IOMemoryDescriptor::withPhysicalAddress(
				(IOPhysicalAddress)base, (IOByteCount)size,
				kIODirectionNone | kIOMemoryMapperNone);
			if (desc) {
				map = desc->map(kIOMapAnywhere);
				desc->release();
			}
		}
		if (!map)
			continue;
		c->maps[i] = map;
		c->is64[i] = is64;
		bars->bases[i] = (size_t)map->getVirtualAddress();
		if (is64 && i < 5) {
			bars->bases[i + 1] = (size_t)map->getVirtualAddress();
			i++;
		}
	}
	return 0;
}

#ifndef EVCORE_NO_RPC
/* ---- EVRP server over virtio-serial ---- */

extern "C" {
extern int vn_rdwr(enum uio_rw, struct vnode *, caddr_t, int, off_t, enum uio_seg,
    int, kauth_cred_t, int *, proc_t);
extern kern_return_t KUNCExecute(char *, int, int);
extern proc_t proc_self(void);
extern int _ZN14IOPMrootDomain13restartSystemEv;
extern int _ZN14IOPMrootDomain14shutdownSystemEv;
}

static uint32_t sSpawnSeq;
static volatile int sShutdownMode = -1;

/* Execute a script in user context. Real macOS launchd (14+) registers the
 * user-notification (UND) server, so KUNCExecute runs the script directly as
 * root. PureDarwin's launchd registers no UND server and KUNCExecute fails
 * with MACH_SEND_INVALID_DEST; there we fall back to the small launchd runner
 * (/bin/fileos-evrp-runner): write a todo marker containing the script path;
 * the runner picks it up, deletes the marker and runs the script. */
static int ev_runner_present(void)
{
	vfs_context_t ctx = vfs_context_create(nullptr);
	vnode_t vp = nullptr;
	int ok = (vnode_open("/usr/local/bin/evcore-evrp-runner", FREAD, 0, 0, &vp, ctx) == 0);
	if (ok) {
		vnode_close(vp, FREAD, ctx);
		vfs_context_rele(ctx);
		return 1;
	}
	vfs_context_rele(ctx);
	return 0;
}

static int32_t ev_kick_script(const char *script_path)
{
	/* If the launchd todo-runner is installed, prefer it: KUNCExecute on this
	 * image can return success yet never run the script.  Otherwise try
	 * KUNCExecute (real macOS launchd UND); PureDarwin's launchd has no UND
	 * server and can return 0 without running it, so always drop the todo file
	 * as well. */
	if (!ev_runner_present()) {
		(void)KUNCExecute((char *)script_path, 0 /* kOpenAppAsRoot */, 0 /* kOpenApplicationPath */);
	}
	uint32_t seq = ++sSpawnSeq;
	char todo[160];
	snprintf(todo, sizeof(todo), "/tmp/evcore-todo-%08x", seq);
	vfs_context_t ctx = vfs_context_create(nullptr);
	vnode_t vp = nullptr;
	if (vnode_open(todo, FWRITE | O_CREAT | O_TRUNC, 0644, 0, &vp, ctx) != 0) {
		vfs_context_rele(ctx);
		return -5;
	}
	int resid = 0;
	vn_rdwr(UIO_WRITE, vp, (caddr_t)script_path, (int)strlen(script_path), 0,
	    UIO_SYSSPACE, 0, kauth_cred_get(), &resid, proc_self());
	vnode_close(vp, 0, ctx);
	vfs_context_rele(ctx);
	return 0;
}

struct EvProc {
	int used;
	uint64_t pid;
	uint64_t seq;
	uint64_t off_out;
	uint64_t off_err;
	int reaped;
	int32_t code;
	int32_t sig;
	char out_path[160];
	char err_path[160];
	char rc_path[160];
	char pid_path[160];
};
static EvProc sProcs[16];

static EvProc *find_proc(uint64_t pid)
{
	for (int i = 0; i < 16; i++)
		if (sProcs[i].used && sProcs[i].pid == pid)
			return &sProcs[i];
	return nullptr;
}

static size_t sh_quote(char *out, size_t cap, const char *in, size_t len)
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

static int32_t d_read_file(void *c, const uint8_t *path, size_t plen, uint64_t off,
    uint8_t *buf, size_t len)
{
	(void)c;
	char p[512];
	if (ev_path(path, plen, p, sizeof(p)) < 0)
		return -22;
	vfs_context_t ctx = vfs_context_create(nullptr);
	vnode_t vp = nullptr;
	if (vnode_open(p, FREAD, 0, 0, &vp, ctx) != 0) {
		vfs_context_rele(ctx);
		return -2;
	}
	int resid = 0;
	int rc = vn_rdwr(UIO_READ, vp, (caddr_t)buf, (int)len, (off_t)off, UIO_SYSSPACE,
	    0, kauth_cred_get(), &resid, proc_self());
	vnode_close(vp, 0, ctx);
	vfs_context_rele(ctx);
	if (rc != 0)
		return -5;
	return (int32_t)(len - (size_t)resid);
}

static int32_t d_write_file(void *c, const uint8_t *path, size_t plen, uint64_t off,
    const uint8_t *data, size_t len)
{
	(void)c;
	char p[512];
	if (ev_path(path, plen, p, sizeof(p)) < 0)
		return -22;
	vfs_context_t ctx = vfs_context_create(nullptr);
	vnode_t vp = nullptr;
	int flags = FWRITE | O_CREAT | (off == 0 ? O_TRUNC : 0);
	if (vnode_open(p, flags, 0644, 0, &vp, ctx) != 0) {
		vfs_context_rele(ctx);
		return -2;
	}
	int resid = 0;
	int rc = vn_rdwr(UIO_WRITE, vp, (caddr_t)data, (int)len, (off_t)off, UIO_SYSSPACE,
	    0, kauth_cred_get(), &resid, proc_self());
	vnode_close(vp, 0, ctx);
	vfs_context_rele(ctx);
	if (rc != 0)
		return -5;
	return (int32_t)(len - (size_t)resid);
}

static int32_t d_stat_file(void *c, const uint8_t *path, size_t plen, uint64_t *size,
    uint32_t *mode, uint64_t *mtime, uint8_t *is_dir, uint8_t *symlink)
{
	(void)c;
	char p[512];
	if (ev_path(path, plen, p, sizeof(p)) < 0)
		return -22;
	vfs_context_t ctx = vfs_context_create(nullptr);
	vnode_t vp = nullptr;
	if (vnode_lookup(p, VNODE_LOOKUP_NOFOLLOW, &vp, ctx) != 0) {
		vfs_context_rele(ctx);
		return -2;
	}
	struct vnode_attr va;
	VATTR_INIT(&va);
	VATTR_WANTED(&va, va_data_size);
	VATTR_WANTED(&va, va_mode);
	VATTR_WANTED(&va, va_modify_time);
	VATTR_WANTED(&va, va_type);
	int remain = vnode_getattr(vp, &va, ctx);
	vnode_put(vp);
	vfs_context_rele(ctx);
	if (remain != 0)
		return -5;
	*size = VATTR_IS_SUPPORTED(&va, va_data_size) ? va.va_data_size : 0;
	*mode = VATTR_IS_SUPPORTED(&va, va_mode) ? va.va_mode : 0;
	*mtime = VATTR_IS_SUPPORTED(&va, va_modify_time) ? (uint64_t)va.va_modify_time.tv_sec : 0;
	*is_dir = (VATTR_IS_SUPPORTED(&va, va_type) && va.va_type == VDIR) ? 1 : 0;
	*symlink = (VATTR_IS_SUPPORTED(&va, va_type) && va.va_type == VLNK) ? 1 : 0;
	return 0;
}

extern "C" {
extern errno_t VNOP_OPEN(vnode_t, int, vfs_context_t);
extern errno_t VNOP_CLOSE(vnode_t, int, vfs_context_t);
extern errno_t VNOP_READDIR(vnode_t, struct uio *, int, int *, int *, vfs_context_t);
}

static int32_t d_list_dir(void *c, const uint8_t *path, size_t plen, uint8_t *out, size_t cap)
{
	(void)c;
	char p[512];
	if (ev_path(path, plen, p, sizeof(p)) < 0)
		return -22;
	if (cap < 4)
		return -22;
	vfs_context_t ctx = vfs_context_create(nullptr);
	vnode_t vp = nullptr;
	if (vnode_lookup(p, 0, &vp, ctx) != 0) {
		vfs_context_rele(ctx);
		return -2;
	}
	struct vnode_attr va;
	VATTR_INIT(&va);
	VATTR_WANTED(&va, va_type);
	if (vnode_getattr(vp, &va, ctx) != 0 || va.va_type != VDIR) {
		vnode_put(vp);
		vfs_context_rele(ctx);
		return -20;
	}
	/* Enumerate this directory only (VNOP_READDIR, extended direntry on APFS);
	 * vnode_iterate walks the whole mount and is unbounded on the root volume. */
	enum { RBUF_SZ = 32768 };
	uint8_t *rbuf = (uint8_t *)IOMalloc(RBUF_SZ);
	if (!rbuf) {
		vnode_put(vp);
		vfs_context_rele(ctx);
		return -12;
	}
	size_t pos = 4;
	uint32_t count = 0;
	int eofflag = 0;
	off_t dirpos = 0;
	int opened = (VNOP_OPEN(vp, FREAD, ctx) == 0);
	/* APFS extended direntries carry d_seekoff; use the last entry's cookie as the next
	 * offset when the filesystem leaves uio_offset unchanged, and stop on no progress. */
	int full = 0;
	for (int pages = 0; pages < 64 && !full; pages++) {
		off_t prev = dirpos;
		uio_t uio = uio_create(1, dirpos, UIO_SYSSPACE, UIO_READ);
		if (!uio)
			break;
		uio_addiov(uio, (user_addr_t)(uintptr_t)rbuf, RBUF_SZ);
		int nent = 0;
		int err = VNOP_READDIR(vp, uio, VNODE_READDIR_EXTENDED | VNODE_READDIR_REQSEEKOFF, &eofflag, &nent, ctx);
		size_t got = RBUF_SZ - (size_t)uio_resid(uio);
		off_t next = uio_offset(uio);
		uio_free(uio);

		if (err != 0 || got == 0)
			break;
		off_t seekoff = 0;
		size_t off = 0;
		/* d_reclen gives the actual record size; do not compare against sizeof(direntry)
		 * (which includes the full 1024-byte d_name array and can exceed the buffer). */
		while (off + 21 <= got) {
			struct direntry *de = (struct direntry *)(rbuf + off);
			if (de->d_reclen == 0 || de->d_reclen < 21 || off + de->d_reclen > got)
				break;
			if (de->d_seekoff != 0)
				seekoff = (off_t)de->d_seekoff;
			size_t nl = de->d_namlen;
			if (nl > __DARWIN_MAXPATHLEN - 1)
				nl = __DARWIN_MAXPATHLEN - 1;
			if (!(nl == 1 && de->d_name[0] == '.') &&
			    !(nl == 2 && de->d_name[0] == '.' && de->d_name[1] == '.')) {
				if (pos + 4 + nl <= cap) {
					uint32_t l = (uint32_t)nl;
					memcpy(out + pos, &l, 4);
					pos += 4;
					memcpy(out + pos, de->d_name, nl);
					pos += nl;
					count++;
				} else {
					full = 1;
					break;
				}
			}
			off += de->d_reclen;
		}
		if (eofflag)
			break;
		if (next == prev && seekoff != 0)
			next = seekoff;
		if (next == prev)
			break;
		dirpos = next;
	}
	if (opened)
		VNOP_CLOSE(vp, FREAD, ctx);
	IOFree(rbuf, RBUF_SZ);
	vnode_put(vp);
	vfs_context_rele(ctx);
	memcpy(out, &count, 4);
	return (int32_t)pos;
}

extern "C" int unlink1(vfs_context_t ctx, vnode_t start_dvp, user_addr_t path_arg,
    enum uio_seg segflg, int unlink_flags);

static int32_t d_delete_file(void *c, const uint8_t *path, size_t plen, uint8_t recursive)
{
	(void)c;
	char p[512];
	if (ev_path(path, plen, p, sizeof(p)) < 0)
		return -22;
	if (strcmp(p, "/") == 0)
		return -22;
	if (!recursive) {
		/* unlink1() takes the parent directory vnode plus the basename. */
		char dir[512], base[256];
		size_t plen2 = strlen(p), sl = plen2;
		while (sl > 0 && p[sl - 1] != '/')
			sl--;
		if (sl > 0 && plen2 - sl < sizeof(base)) {
			size_t dl = sl - 1;
			if (dl == 0) {
				dir[0] = '/';
				dir[1] = 0;
			} else {
				if (dl >= sizeof(dir)) dl = sizeof(dir) - 1;
				memcpy(dir, p, dl);
				dir[dl] = 0;
			}
			size_t bl = plen2 - sl;
			memcpy(base, p + sl, bl);
			base[bl] = 0;
			vfs_context_t dctx = vfs_context_create(nullptr);
			vnode_t dvp = nullptr;
			int lerr = vnode_lookup(dir, 0, &dvp, dctx);
			if (lerr == 0) {
				int urc = unlink1(dctx, dvp, CAST_USER_ADDR_T(base), UIO_SYSSPACE,
				    VNODE_REMOVE_SKIP_NAMESPACE_EVENT | VNODE_REMOVE_NO_AUDIT_PATH);
				vnode_put(dvp);
				vfs_context_rele(dctx);
				if (urc == 0)
					return 0;
			} else {
				vfs_context_rele(dctx);
			}
		}
	}
	char script_path[160], q[800];
	uint32_t seq = ++sSpawnSeq;
	snprintf(script_path, sizeof(script_path), "/tmp/evcore-rm-%08x", seq);
	if (strlen(p) >= 300)
		return -22;
	sh_quote(q, sizeof(q), p, strlen(p));
	char script[1200];
	int n = snprintf(script, sizeof(script), "#!/bin/sh\nrm %s-- %s\n",
	    recursive ? "-rf " : "-f ", q);
	vfs_context_t wctx = vfs_context_create(nullptr);
	vnode_t wvp = nullptr;
	if (vnode_open(script_path, FWRITE | O_CREAT | O_TRUNC, 0755, 0, &wvp, wctx) == 0) {
		int resid = 0;
		vn_rdwr(UIO_WRITE, wvp, (caddr_t)script, n, 0, UIO_SYSSPACE, 0,
		    kauth_cred_get(), &resid, proc_self());
		vnode_close(wvp, 0, wctx);
	}
	vfs_context_rele(wctx);
	if (ev_kick_script(script_path) != 0)
		return -5;
	/* Wait (bounded) for the helper to remove the path. */
	for (int i = 0; i < 300; i++) {
		vfs_context_t ctx = vfs_context_create(nullptr);
		vnode_t vp = nullptr;
		int err = vnode_lookup(p, VNODE_LOOKUP_NOFOLLOW, &vp, ctx);
		if (err != 0) {
			vfs_context_rele(ctx);
			return 0;
		}
		vnode_put(vp);
		vfs_context_rele(ctx);
		IODelay(10000);
	}
	return -5;
}

static int32_t d_proc_spawn(void *c, const uint8_t *shell, size_t shell_len,
    const struct EvrpStr *argv, size_t argc, const uint8_t *cwd, size_t cwd_len,
    const struct EvrpStr *env, size_t envc, uint32_t timeout_sec, uint64_t *out_pid)
{
	(void)c; (void)timeout_sec;
	char cmd[1800];
	size_t clen = 0;
	int slot = -1;
	for (int i = 0; i < 16; i++)
		if (!sProcs[i].used) { slot = i; break; }
	if (slot < 0) {
		/* Reclaim a slot whose process already finished (reported or killed): the
		 * host only polls until exited and sends KILL on timeout, and a killed
		 * process never writes its rc file, so also test liveness via proc_find. */
		for (int i = 0; i < 16; i++) {
			if (!sProcs[i].used)
				continue;
			if (sProcs[i].reaped) { slot = i; break; }
			char rb[8];
			int32_t rn = d_read_file(nullptr, (const uint8_t *)sProcs[i].rc_path,
			    strlen(sProcs[i].rc_path), 0, (uint8_t *)rb, 1);
			if (rn > 0) { slot = i; break; }
			char pb[32];
			int32_t pn = d_read_file(nullptr, (const uint8_t *)sProcs[i].pid_path,
			    strlen(sProcs[i].pid_path), 0, (uint8_t *)pb, sizeof(pb) - 1);
			if (pn > 0) {
				pb[pn] = 0;
				int pidv = 0;
				for (char *q = pb; *q >= 0x30 && *q <= 0x39; q++)
					pidv = pidv * 10 + (*q - 0x30);
				if (pidv > 1) {
					proc_t pr = proc_find(pidv);
					if (pr)
						proc_rele(pr);
					else { slot = i; break; }
				}
			}
		}
	}
	if (slot < 0)
		return -12;
	uint32_t seq = ++sSpawnSeq;
	char out_path[160], err_path[160], script_path[160], rc_path[160], pid_path[160];
	snprintf(out_path, sizeof(out_path), "/tmp/evcore-out-%08x", seq);
	snprintf(err_path, sizeof(err_path), "/tmp/evcore-err-%08x", seq);
	snprintf(script_path, sizeof(script_path), "/tmp/evcore-sh-%08x", seq);
	snprintf(rc_path, sizeof(rc_path), "/tmp/evcore-rc-%08x", seq);
	snprintf(pid_path, sizeof(pid_path), "/tmp/evcore-pid-%08x", seq);
	if (cwd_len > 0 && cwd_len < 300) {
		char q[400];
		sh_quote(q, sizeof(q), (const char *)cwd, cwd_len);
		clen += (size_t)snprintf(cmd + clen, sizeof(cmd) - clen, "cd %s && ", q);
	}
	if (clen + 16 < sizeof(cmd))
		clen += (size_t)snprintf(cmd + clen, sizeof(cmd) - clen, "( ");
	if (shell_len > 0) {
		if (clen + shell_len + 8 < sizeof(cmd)) {
			memcpy(cmd + clen, shell, shell_len);
			clen += shell_len;
		}
	} else if (argc > 0) {
		for (size_t i = 0; i < argc && clen + 8 < sizeof(cmd); i++) {
			cmd[clen++] = ' ';
			clen += sh_quote(cmd + clen, sizeof(cmd) - clen, (const char *)argv[i].p, argv[i].len);
		}
	} else {
		return -22;
	}
	if (clen + 160 < sizeof(cmd))
		clen += (size_t)snprintf(cmd + clen, sizeof(cmd) - clen,
		    " ) > %s 2> %s", out_path, err_path);
	cmd[clen < sizeof(cmd) ? clen : sizeof(cmd) - 1] = '\0';
	{
		char script[2600];
		int n = snprintf(script, sizeof(script),
		    "#!/bin/sh\necho $$ > %s\n", pid_path);
		for (size_t i = 0; i < envc && n < (int)sizeof(script) - 64; i++) {
			char qv[600];
			sh_quote(qv, sizeof(qv), (const char *)env[i].p, env[i].len);
			n += snprintf(script + n, sizeof(script) - (size_t)n, "export %s\n", qv);
		}
		n += snprintf(script + n, sizeof(script) - (size_t)n,
		    "%s\necho $? > %s\n", cmd, rc_path);
		vfs_context_t wctx = vfs_context_create(nullptr);
		vnode_t wvp = nullptr;
		if (vnode_open(script_path, FWRITE | O_CREAT | O_TRUNC, 0755, 0, &wvp, wctx) == 0) {
			int resid = 0;
			vn_rdwr(UIO_WRITE, wvp, (caddr_t)script, n, 0, UIO_SYSSPACE, 0,
			    kauth_cred_get(), &resid, proc_self());
			vnode_close(wvp, 0, wctx);
		}
		vfs_context_rele(wctx);
	}
	if (ev_kick_script(script_path) != 0)
		return -5;
	sProcs[slot].used = 1;
	sProcs[slot].pid = (uint64_t)seq;
	sProcs[slot].seq = seq;
	sProcs[slot].off_out = 0;
	sProcs[slot].off_err = 0;
	sProcs[slot].reaped = 0;
	sProcs[slot].code = 0;
	sProcs[slot].sig = 0;
	{
		size_t l1 = strlen(out_path) + 1;
		if (l1 > sizeof(sProcs[slot].out_path)) l1 = sizeof(sProcs[slot].out_path);
		memcpy(sProcs[slot].out_path, out_path, l1);
		size_t l2 = strlen(err_path) + 1;
		if (l2 > sizeof(sProcs[slot].err_path)) l2 = sizeof(sProcs[slot].err_path);
		memcpy(sProcs[slot].err_path, err_path, l2);
		size_t l3 = strlen(rc_path) + 1;
		if (l3 > sizeof(sProcs[slot].rc_path)) l3 = sizeof(sProcs[slot].rc_path);
		memcpy(sProcs[slot].rc_path, rc_path, l3);
		size_t l4 = strlen(pid_path) + 1;
		if (l4 > sizeof(sProcs[slot].pid_path)) l4 = sizeof(sProcs[slot].pid_path);
		memcpy(sProcs[slot].pid_path, pid_path, l4);
	}
	*out_pid = (uint64_t)seq;
	return 0;
}

static ssize_t d_read_new(const char *path, uint64_t *off, uint8_t *buf, size_t cap)
{
	int32_t n = d_read_file(nullptr, (const uint8_t *)path, strlen(path), *off, buf, cap);
	if (n <= 0)
		return 0;
	*off += (uint64_t)n;
	return n;
}

static int32_t d_proc_poll(void *c, uint64_t pid, uint8_t *out, size_t outcap, size_t *outlen,
    uint8_t *err, size_t errcap, size_t *errlen, uint8_t *exited, int32_t *code, int32_t *sig)
{
	(void)c;
	EvProc *p = find_proc(pid);
	if (!p)
		return -3;
	*outlen = (size_t)d_read_new(p->out_path, &p->off_out, out, outcap);
	*errlen = (size_t)d_read_new(p->err_path, &p->off_err, err, errcap);
	if (!p->reaped) {
		/* If no rc file yet, check whether the shell process is still alive. */
		char rb0[32];
		int32_t rn0 = d_read_file(nullptr, (const uint8_t *)p->rc_path, strlen(p->rc_path),
		    0, (uint8_t *)rb0, 1);
		if (rn0 <= 0) {
			char pb[32];
			int32_t pn = d_read_file(nullptr, (const uint8_t *)p->pid_path,
			    strlen(p->pid_path), 0, (uint8_t *)pb, sizeof(pb) - 1);
			if (pn > 0) {
				pb[pn] = '\0';
				int pidv = 0;
				for (char *q = pb; *q >= '0' && *q <= '9'; q++)
					pidv = pidv * 10 + (*q - '0');
				if (pidv > 1) {
					proc_t pr = proc_find(pidv);
					if (pr) {
						proc_rele(pr);
					} else {
						p->reaped = 1;
						p->code = -9;
						p->sig = 9;
					}
				}
			}
		}
	}
	{
		char rb[32];
		int32_t rn = d_read_file(nullptr, (const uint8_t *)p->rc_path, strlen(p->rc_path),
		    0, (uint8_t *)rb, sizeof(rb) - 1);
		if (rn > 0) {
			rb[rn] = '\0';
			int32_t code = 0;
			for (char *q = rb; *q >= '0' && *q <= '9'; q++)
				code = code * 10 + (*q - '0');
			p->reaped = 1;
			p->code = code;
			p->sig = 0;
			*outlen += (size_t)d_read_new(p->out_path, &p->off_out,
			    out + *outlen, outcap - *outlen);
			*errlen += (size_t)d_read_new(p->err_path, &p->off_err,
			    err + *errlen, errcap - *errlen);
		}
	}
	*exited = (uint8_t)p->reaped;
	*code = p->code;
	*sig = p->sig;
	if (p->reaped) {
		/* Release the table slot once the caller has observed the exit status.
		 * The job table in the Rust core drops the job right after this poll, so
		 * no further poll/kill for this pid is expected; keeping the slot would
		 * exhaust the 16-entry table after 16 EXEC requests. */
		p->used = 0;
		p->pid = 0;
	}
	return 0;
}

extern "C" {
extern int _proc_signal(int, int);
}

static int32_t d_proc_kill(void *c, uint64_t pid)
{
	(void)c;
	EvProc *p = find_proc(pid);
	if (!p)
		return -3;
	char pb[32];
	int32_t rn = d_read_file(nullptr, (const uint8_t *)p->pid_path, strlen(p->pid_path),
	    0, (uint8_t *)pb, sizeof(pb) - 1);
	if (rn <= 0)
		return -3;
	pb[rn] = '\0';
	int pidv = 0;
	for (char *q = pb; *q >= '0' && *q <= '9'; q++)
		pidv = pidv * 10 + (*q - '0');
	if (pidv <= 1)
		return -3;
	/* SIGKILL = 9; fire from a helper script so the kill itself runs in user context. */
	char script_path[160], cmd[64];
	uint32_t seq = ++sSpawnSeq;
	snprintf(script_path, sizeof(script_path), "/tmp/evcore-kill-%08x", seq);
	snprintf(cmd, sizeof(cmd), "#!/bin/sh\npkill -9 -P %d 2>/dev/null; kill -9 %d 2>/dev/null\n", pidv, pidv);
	vfs_context_t wctx = vfs_context_create(nullptr);
	vnode_t wvp = nullptr;
	if (vnode_open(script_path, FWRITE | O_CREAT | O_TRUNC, 0755, 0, &wvp, wctx) == 0) {
		int resid = 0;
		vn_rdwr(UIO_WRITE, wvp, (caddr_t)cmd, (int)strlen(cmd), 0, UIO_SYSSPACE, 0,
		    kauth_cred_get(), &resid, proc_self());
		vnode_close(wvp, 0, wctx);
	}
	vfs_context_rele(wctx);
	ev_kick_script(script_path);
	return 0;
}

static int32_t d_shutdown(void *c, uint8_t mode)
{
	(void)c;
	sShutdownMode = (int)mode;
	return 0;
}

static int32_t d_set_display(void *c, uint32_t width, uint32_t height)
{
	(void)c;
#ifndef EVCORE_NO_GPU
	if (!sGpu)
		return -19;
	sGpu->applyExternalResize(width, height);
	return 0;
#else
	(void)width; (void)height;
	return -19;
#endif
}

/* evio control plane (channel 0) callbacks: no ctx parameter. */
static int32_t d_ctrl_set_display(uint32_t width, uint32_t height)
{
	return d_set_display(NULL, width, height);
}

static void d_ctrl_get_display(uint32_t *width, uint32_t *height)
{
#ifndef EVCORE_NO_GPU
	if (sGpu) {
		if (width) *width = sGpu->displayWidth();
		if (height) *height = sGpu->displayHeight();
		return;
	}
#endif
	if (width) *width = 0;
	if (height) *height = 0;
}

static EvioBlkDriver *sBlkDriver;
static EvioNetDriver *sNetDriver;

/* Phase G: evio control-plane VOLUME_ADD/REMOVE callback. */
static int32_t d_ctrl_volume(uint32_t volume, uint64_t sectors, uint8_t read_only, uint8_t add)
{
	EvioBlkDriver *drv = sBlkDriver;
	if (!drv)
		return -19;
	if (volume == 0 || volume >= (uint32_t)EvioBlkDriver::kMaxVolumes)
		return -22;
	if (add) {
		if (sectors == 0)
			return -22;
		return drv->addVolume(volume, sectors, read_only != 0) ? 0 : -12;
	}
	return drv->removeVolume(volume) ? 0 : -2;
}

/* Phase H: evio control-plane PORT_ADD/REMOVE callback. Creates/removes a child
 * EvioNetPort on the shared virtio-net controller (port 0 is the default NIC). */
static int32_t d_ctrl_port(uint32_t port, const uint8_t *mac, uint8_t add)
{
	EvioNetDriver *drv = sNetDriver;
	if (!drv)
		return -19;
	if (port == 0 || port >= (uint32_t)EvioNetDriver::kMaxPorts)
		return -22;
	if (add) {
		if (!mac)
			return -22;
		return drv->addPort(port, mac) ? 0 : -12;
	}
	return drv->removePort(port) ? 0 : -2;
}

struct FileOpsTable sRpcOps = {
	nullptr,
	d_read_file, d_write_file, d_stat_file, d_list_dir, d_delete_file,
	d_proc_spawn, d_proc_poll, d_proc_kill, d_shutdown, d_set_display, nullptr, nullptr, nullptr, nullptr, nullptr,
};

static void evcore_rpc_thread(void *arg, wait_result_t)
{
	EvHalCtx *c = (EvHalCtx *)arg;
	IORecursiveLock *lock = c && c->lock ? c->lock : sCoreLock;
	for (;;) {
		IORecursiveLockLock(lock);
		evio_channel_poll();
		virtio_rpc_poll_evio();
		IORecursiveLockUnlock(lock);
		if (sShutdownMode >= 0) {
			IODelay(150000);
			int mode = sShutdownMode;
			sShutdownMode = -1;
			IOPMrootDomain *pm = IOService::getPMRootDomain();
			if (pm) {
				void *pmv = (void *)pm;
				if (mode == 2)
					((void (*)(void *))(&_ZN14IOPMrootDomain13restartSystemEv))(pmv);
				else
					((void (*)(void *))(&_ZN14IOPMrootDomain14shutdownSystemEv))(pmv);
			}
		}
		IODelay(2000);
	}
}

#endif
static bool sBalKeep;
static IOService *sEvService;
static void ev_input_poll_thread(void *arg, wait_result_t);
static void ev_balloon_thread(void *arg, wait_result_t);

static void ev_run_device(EvHalCtx *c, struct HalTable *hal, uint16_t did)
{
	struct BarMap bars;
	memset(&bars, 0, sizeof(bars));
	ev_map_bars(c, &bars);
	/* enable memory space + bus master, disable interrupts */
	UInt16 cmd = c->pci->configRead16(kIOPCIConfigCommand);
	cmd |= 0x6;
	cmd &= ~(uint16_t)0x400;
	c->pci->configWrite16(kIOPCIConfigCommand, cmd);

	uint32_t type = (uint32_t)(did - 0x1040);
	if (type == 1) {
		ev_report("net id=%04x -> EvioNetDriver registered\n", did);
	} else if (type == 2) {
		ev_report("blk id=%04x -> EvioBlkDriver registered\n", did);
	} else if (type == 3) {
		/* virtio-serial is a console/port device only: EVRP is served on evio-channel
		 * (1af4:106a) in evio mode.  Do not start the shared RPC server here. */
		int32_t rc = virtio_serial_init_pci(hal, &bars);
		int32_t port = -1;
		if (rc == 0) {
			for (int i = 0; i < 2000; i++) {
				virtio_serial_poll();
				port = virtio_serial_port();
				if (port > 0)
					break;
				IODelay(1000);
			}
			if (port > 0)
				virtio_serial_shutdown();
		}
		ev_report("serial id=%04x init=%d port=%d -> SERIAL_TEST %s\n", did,
			(int)rc, (int)port, (rc == 0 && port > 0) ? "PASS" : "FAIL");
	} else if (type == 4) {
		struct EvRngTest r;
		ev_rng_selftest(hal, &bars, &r);
		ev_report("rng id=%04x init_rc=%d feats=0x%llx n1=%d n2=%d data=%02x%02x%02x%02x -> RNG_TEST %s\n",
			did, (int)r.init_rc, (unsigned long long)r.feats, r.n1, r.n2, r.data[0], r.data[1],
			r.data[2], r.data[3], r.pass ? "PASS" : "FAIL");
		/* Re-init after the selftest shut the device down and feed the XNU
		 * CSPRNG entropy pool through the native write_random() hook. */
		if (virtio_rng_init_pci_inst(0, hal, &bars) == 0) {
			uint8_t rnd[64];
			int n = virtio_rng_read_inst(0, rnd, sizeof(rnd));
			if (n > 0) {
				int wr = write_random(rnd, (unsigned int)n);
				ev_report("virtio-rng wrote %d bytes to XNU random (ret=%d)\n", n, wr);
			} else {
				virtio_rng_shutdown_inst(0);
			}
		}
	} else if (type == 5) {
		struct EvBalloonTest r;
		ev_balloon_selftest(hal, &bars, &r);
		ev_report("balloon id=%04x feats=0x%llx num=%u inf=%d actual_inf=%u def=%d actual_def=%u -> BALLOON_TEST %s\n",
			did, (unsigned long long)r.feats, r.num_pages, r.inf_rc,
			r.actual_after_inf, r.def_rc, r.actual_after_def,
			r.pass ? "PASS" : "FAIL");
		/* Re-init after the selftest shut the device down and register a native
		 * balloon thread following config num_pages. */
		if (virtio_balloon_init_pci(hal, &bars) == 0) {
			sBalKeep = true;
			thread_t th = NULL;
			if (kernel_thread_start(ev_balloon_thread, NULL, &th) == KERN_SUCCESS) {
				thread_deallocate(th);
				ev_report("virtio-balloon registered as native balloon device\n");
			} else {
				virtio_balloon_shutdown();
			}
		}
	} else if (type == 18) {
		struct EvInputTest r;
		ev_input_selftest(hal, &bars, &r);
		ev_report("input id=%04x name=\"%s\" has_key=%d feats=0x%llx -> INPUT_TEST %s\n",
			did, r.name, r.has_key, (unsigned long long)r.feats,
			r.pass ? "PASS" : "FAIL");
		if (virtio_input_init_pci(hal, &bars) == 0) {
			EvKeyboard *kbd = new EvKeyboard;
			IOService *parent = sEvService ? sEvService : (IOService *)c->pci;
			if (kbd && kbd->init(NULL)) {
				if (kbd->attach(parent)) {
					kbd->start(parent);
					kbd->registerService();
					sBalKeep = true;
					thread_t th = NULL;
					if (kernel_thread_start(ev_input_poll_thread, kbd, &th) == KERN_SUCCESS)
						thread_deallocate(th);
				} else {
					kbd->release();
				}
			} else if (kbd) {
				kbd->release();
			}
		}
#ifndef EVCORE_NO_GPU
	} else if (type == 16) {
		struct EvioGpuTest r;
		ev_gpu_selftest(hal, &bars, &r);
		ev_report("gpu id=%04x init=%d feats=0x%llx disp_rc=%d disp=%ux%u fb_rc=%d fb=%ux%u stride=%u flush=%d -> GPU_TEST %s\n",
			did, (int)r.init_rc, (unsigned long long)r.feats, (int)r.disp_rc, r.disp_w, r.disp_h,
			(int)r.fb_rc, r.width, r.height, r.stride, (int)r.flush_rc,
			r.pass ? "PASS" : "FAIL");
#endif
	} else if (type == 25) {
		struct EvSndTest r;
		ev_snd_selftest(hal, &bars, &r);
		ev_report("snd id=%04x init_rc=%d feats=0x%llx streams=%u dir=%u setup=%d play=%d -> SND_TEST %s\n",
			did, (int)r.init_rc, (unsigned long long)r.feats, r.streams, r.direction, r.setup_rc, r.play_rc,
			r.pass ? "PASS" : "FAIL");
	} else if (did == 0x106a) {
		struct EvEvioTest r;
		ev_evio_selftest(hal, &bars, &r);
		ev_report("evio-channel id=%04x state=%d send=%d recv=%d data=%.32s -> EVIO_CHANNEL_TEST %s\n",
			did, r.state, r.send_rc, r.recv_rc, r.data, r.ch_pass ? "PASS" : "FAIL");
#ifndef EVCORE_NO_RPC
		/* EVRP over evio-channel: the private evio device replaces virtio-serial as
		 * the primary host<->guest control channel. Re-init after the selftest tore it
		 * down (selftest calls evio_channel_shutdown), then serve EVRP on channel 1. */
		if (!sRpcActive && !sEvioRpc) {
			sSerialPci = c->pci;
			int32_t irc = evio_channel_init_pci(hal, &bars);
			if (irc == 0) {
				evio_channel_connect(1);
				for (int i = 0; i < 2000; i++) {
					evio_channel_poll();
					if (evio_channel_state() == 2)
						break;
					IODelay(1000);
				}
				if (evio_channel_state() == 2) {
					int32_t rrc = virtio_rpc_init(&sRpcOps, (const uint8_t *)"darwin",
					    (const uint8_t *)"fileos-darwin-1");
					if (rrc == 0) {
						sRpcActive = true;
						sEvioRpc = true;
						ev_report("evrp: evio-channel rpc_init=%d\n", (int)rrc);
					}
					int32_t crc = evio_ctrl_init(d_ctrl_set_display, d_ctrl_get_display);
					evio_ctrl_set_hotplug(d_ctrl_volume, d_ctrl_port);
					ev_report("evio-ctrl: init=%d negotiated=%d caps=%x\n",
					    (int)crc, (int)evio_ctrl_negotiated(), (unsigned)evio_ctrl_caps());
				}
			}
		}
#endif
	} else if (did == 0x106b) {
		struct EvEvioTest r;
		ev_evio_selftest(hal, &bars, &r);
		ev_report("evio-shmem id=%04x base=%llx size=%llu notify=%d -> EVIO_SHMEM_TEST %s\n",
			did, (unsigned long long)r.shm_base, (unsigned long long)r.shm_size,
			r.shm_notify_rc, r.shm_pass ? "PASS" : "FAIL");
		/* Map the shared window and attach/initialise the frozen v1 header. */
		if (r.shm_base && r.shm_size >= 4096) {
			IOMemoryDescriptor *wd = IOMemoryDescriptor::withPhysicalAddress(
			    (IOPhysicalAddress)r.shm_base, (IOByteCount)r.shm_size,
			    kIODirectionOutIn | kIOMemoryMapperNone);
			IOMemoryMap *wm = wd ? wd->map(kIOMapAnywhere) : NULL;
			if (wd) wd->release();
			if (wm) {
				uint8_t *wb = (uint8_t *)wm->getVirtualAddress();
				int32_t wrc = evio_shmem_win_init(wb, (size_t)r.shm_size, 256, 0, 0);
				ev_report("evio-shmem win: map=%p init=%d\n", wb, (int)wrc);
				wm->release();
			} else {
				ev_report("evio-shmem win: map failed\n");
			}
		}
	}
}


/* ---- real virtio-blk (IOBlockStorageDevice) and virtio-net (IOEthernetController) ---- */

static int ev_dev_on(EvHalCtx *c, struct BarMap *bars, uint16_t did)
{
	if (ev_map_bars(c, bars) != 0)
		return -1;
	UInt16 cmd = c->pci->configRead16(kIOPCIConfigCommand);
	cmd |= 0x6;
	cmd &= ~(uint16_t)0x400;
	c->pci->configWrite16(kIOPCIConfigCommand, cmd);
	(void)did;
	return 0;
}

#define super IOService
OSDefineMetaClassAndStructors(EvioBlkDriver, IOService)

bool EvioBlkDriver::start(IOService *provider)
{
	if (!super::start(provider))
		return false;
	fCtx = (EvHalCtx *)IOMalloc(sizeof(EvHalCtx));
	if (!fCtx)
		return false;
	memset(fCtx, 0, sizeof(*fCtx));
	fCtx->pci = OSDynamicCast(IOPCIDevice, provider);
	if (!fCtx->pci) {
		IOFree(fCtx, sizeof(EvHalCtx));
		return false;
	}
	fCtx->pci->retain();
	if (!fCtx->pci->open(this)) {
		fCtx->pci->release();
		IOFree(fCtx, sizeof(EvHalCtx));
		return false;
	}
	fCtx->lock = IORecursiveLockAlloc();
	ev_hal_init_ctx(fCtx);
	fInst = -1;
	struct BarMap bars;
	memset(&bars, 0, sizeof(bars));
	if (ev_dev_on(fCtx, &bars, 0x1042) != 0) {
		fCtx->pci->close(this);
		fCtx->pci->release();
		IOFree(fCtx, sizeof(EvHalCtx));
		return false;
	}
	IORecursiveLockLock(fCtx->lock);
	fInst = virtio_blk_alloc_inst();
	if (fInst >= 0 && virtio_blk_init_pci_inst(fInst, &fCtx->hal, &bars) != 0) {
		virtio_blk_free_inst(fInst);
		fInst = -1;
	}
	if (fInst >= 0) {
		fCapacity = virtio_blk_capacity_inst(fInst);
		fBlockSize = virtio_blk_block_size_inst(fInst);
		if (fBlockSize == 0)
			fBlockSize = 512;
	}
	IORecursiveLockUnlock(fCtx->lock);
	if (fInst < 0 || fCapacity == 0)
		return false;
	for (int i = 0; i < kMaxVolumes; i++)
		fDisks[i] = NULL;
	EvioBlkDisk *disk = new EvioBlkDisk;
	if (!disk || !disk->initWithController(this, 0, fCapacity, fBlockSize, false)) {
		if (disk) disk->release();
		return false;
	}
	if (!disk->attach(this) || !disk->start(this)) {
		disk->release();
		return false;
	}
	fDisks[0] = disk;
	sBlkDriver = this;
	disk->registerService();
	registerService();
	ev_report("evio-blk%d: /dev/evio-blk%d cap=%llu block=%u\n",
	    fInst, fInst, (unsigned long long)fCapacity, (unsigned)fBlockSize);
	return true;
}

void EvioBlkDriver::stop(IOService *provider)
{
	if (fCtx && fCtx->lock)
		IORecursiveLockLock(fCtx->lock);
	if (fInst >= 0) {
		virtio_blk_shutdown_inst(fInst);
		fInst = -1;
	}
	if (fCtx && fCtx->lock)
		IORecursiveLockUnlock(fCtx->lock);
	if (sBlkDriver == this)
		sBlkDriver = NULL;
	for (int i = 0; i < kMaxVolumes; i++) {
		if (fDisks[i]) {
			fDisks[i]->terminate();
			fDisks[i]->release();
			fDisks[i] = NULL;
		}
	}
	super::stop(provider);
}

bool EvioBlkDriver::addVolume(UInt32 volume, UInt64 sectors, bool readOnly)
{
	if (volume == 0 || volume >= (UInt32)kMaxVolumes || fInst < 0)
		return false;
	if (fDisks[volume])
		return false;
	EvioBlkDisk *disk = new EvioBlkDisk;
	if (!disk || !disk->initWithController(this, volume, sectors, fBlockSize, readOnly)) {
		if (disk) disk->release();
		return false;
	}
	if (!disk->attach(this) || !disk->start(this)) {
		disk->release();
		return false;
	}
	fDisks[volume] = disk;
	disk->registerService();
	ev_report("evio-blk: VOLUME_ADD id=%u sectors=%llu ro=%u\n",
	    (unsigned)volume, (unsigned long long)sectors, (unsigned)readOnly);
	return true;
}

bool EvioBlkDriver::removeVolume(UInt32 volume)
{
	if (volume == 0 || volume >= (UInt32)kMaxVolumes)
		return false;
	EvioBlkDisk *disk = fDisks[volume];
	if (!disk)
		return false;
	fDisks[volume] = NULL;
	disk->terminate();
	disk->release();
	ev_report("evio-blk: VOLUME_REMOVE id=%u\n", (unsigned)volume);
	return true;
}

IOReturn EvioBlkDriver::readWrite(bool write, UInt32 volume, UInt64 block, UInt64 nblks, IOMemoryDescriptor *buffer)
{
	EvioBlkDisk *d = volume < (UInt32)kMaxVolumes ? fDisks[volume] : NULL;
	if (!d)
		return kIOReturnNoDevice;
	UInt64 bytes = nblks * fBlockSize;
	UInt64 total = d->sectorCount() * fBlockSize;
	UInt64 off = block * fBlockSize;
	if (off >= total)
		return kIOReturnError;
	if (bytes > total - off)
		bytes = total - off;
	UInt8 *tmp = (UInt8 *)IOMalloc((vm_size_t)32768);
	if (!tmp)
		return kIOReturnNoMemory;
	UInt64 done = 0;
	IOReturn err = kIOReturnSuccess;
	while (done < bytes) {
		UInt32 chunk = (UInt32)((bytes - done) > 32768 ? 32768 : (bytes - done));
		if (write) {
			if (buffer->readBytes((IOByteCount)done, tmp, chunk) != chunk) {
				err = kIOReturnError;
				break;
			}
			IORecursiveLockLock(fCtx->lock);
			int rc = virtio_blk_write_vol_inst(fInst, volume, (off + done) / 512, tmp, chunk);
			IORecursiveLockUnlock(fCtx->lock);
			if (rc < 0) {
				err = kIOReturnError;
				break;
			}
		} else {
			IORecursiveLockLock(fCtx->lock);
			int rc = virtio_blk_read_vol_inst(fInst, volume, (off + done) / 512, tmp, chunk);
			IORecursiveLockUnlock(fCtx->lock);
			if (rc < 0) {
				err = kIOReturnError;
				break;
			}
			if (buffer->writeBytes((IOByteCount)done, tmp, chunk) != chunk) {
				err = kIOReturnError;
				break;
			}
		}
		done += chunk;
	}
	IOFree(tmp, 32768);
	return err;
}

IOReturn EvioBlkDriver::flush(UInt32 volume)
{
	IORecursiveLockLock(fCtx->lock);
	int rc = virtio_blk_flush_vol_inst(fInst, volume);
	IORecursiveLockUnlock(fCtx->lock);
	return rc < 0 ? kIOReturnError : kIOReturnSuccess;
}

OSDefineMetaClassAndStructors(EvioBlkDisk, IOBlockStorageDevice)

bool EvioBlkDisk::initWithController(EvioBlkDriver *controller, UInt32 volume,
    UInt64 sectors, UInt32 blockSize, bool readOnly)
{
	if (!controller)
		return false;
	if (!init(NULL))
		return false;
	fController = controller;
	fVolume = volume;
	fSectors = sectors;
	fBlockSize = blockSize ? blockSize : 512;
	fReadOnly = readOnly;
	OSDictionary *protocol = OSDictionary::withCapacity(1);
	OSString *location = OSString::withCString(kIOPropertyInternalKey);
	if (protocol && location) {
		protocol->setObject(kIOPropertyPhysicalInterconnectLocationKey, location);
		setProperty(kIOPropertyProtocolCharacteristicsKey, protocol);
	}
	if (location) location->release();
	if (protocol) protocol->release();
	setProperty(kIOBlockStorageDeviceTypeKey, kIOBlockStorageDeviceTypeGeneric);
	if (volume == 0) {
		setName("evio-blk");
		setLocation("0");
	} else {
		char nm[32];
		snprintf(nm, sizeof(nm), "evio-blk-vol%u", (unsigned)volume);
		setName(nm);
		char loc[16];
		snprintf(loc, sizeof(loc), "%u", (unsigned)volume);
		setLocation(loc);
	}
	return true;
}

bool EvioBlkDisk::start(IOService *provider)
{
	return IOBlockStorageDevice::start(provider);
}
void EvioBlkDisk::stop(IOService *provider)
{
	IOBlockStorageDevice::stop(provider);
}
void EvioBlkDisk::free()
{
	fController = NULL;
	IOBlockStorageDevice::free();
}

IOReturn EvioBlkDisk::doAsyncReadWrite(IOMemoryDescriptor *buffer, UInt64 block, UInt64 nblks,
	IOStorageAttributes *attributes, IOStorageCompletion *completion)
{
	(void)attributes;
	if (!fController || !buffer)
		return kIOReturnBadArgument;
	bool write = (buffer->getDirection() & kIODirectionOut) != 0;
	IOReturn prep = buffer->prepare();
	if (prep != kIOReturnSuccess)
		return prep;
	if (fReadOnly && write) {
		buffer->complete();
		IOStorage::complete(completion, kIOReturnNotPermitted, 0);
		return kIOReturnSuccess;
	}
	IOReturn ret = fController->readWrite(write, fVolume, block, nblks, buffer);
	buffer->complete();
	IOStorage::complete(completion, ret,
	    ret == kIOReturnSuccess ? nblks * fBlockSize : 0);
	return kIOReturnSuccess;
}

IOReturn EvioBlkDisk::doSynchronize(UInt64 block, UInt64 nblks, IOStorageSynchronizeOptions options)
{
	(void)block; (void)nblks; (void)options;
	return fController ? fController->flush(fVolume) : kIOReturnNoDevice;
}
IOReturn EvioBlkDisk::doEjectMedia(void) { return kIOReturnUnsupported; }
IOReturn EvioBlkDisk::doFormatMedia(UInt64 byteCapacity) { (void)byteCapacity; return kIOReturnUnsupported; }
UInt32 EvioBlkDisk::doGetFormatCapacities(UInt64 *capacities, UInt32 capacitiesMaxCount) const
{
	if (capacities && capacitiesMaxCount && fController)
		capacities[0] = fSectors * fBlockSize;
	return 1;
}
char *EvioBlkDisk::getVendorString(void) { return (char *)"Easy Hypervisor"; }
char *EvioBlkDisk::getProductString(void) { return (char *)"evio-blk"; }
char *EvioBlkDisk::getRevisionString(void) { return (char *)"1.0"; }
char *EvioBlkDisk::getAdditionalDeviceInfoString(void) { return (char *)""; }
IOReturn EvioBlkDisk::reportBlockSize(UInt64 *blockSize)
{
	if (!blockSize || !fController) return kIOReturnBadArgument;
	*blockSize = fBlockSize;
	return kIOReturnSuccess;
}
IOReturn EvioBlkDisk::reportEjectability(bool *isEjectable)
{
	if (isEjectable) *isEjectable = false;
	return kIOReturnSuccess;
}
IOReturn EvioBlkDisk::reportMaxValidBlock(UInt64 *maxBlock)
{
	if (!maxBlock || !fController) return kIOReturnBadArgument;
	UInt64 blocks = fSectors;
	*maxBlock = blocks ? blocks - 1 : 0;
	return kIOReturnSuccess;
}
IOReturn EvioBlkDisk::reportMediaState(bool *mediaPresent, bool *changedState)
{
	if (mediaPresent) *mediaPresent = (fController != NULL && fSectors != 0);
	if (changedState) *changedState = false;
	return kIOReturnSuccess;
}
IOReturn EvioBlkDisk::reportRemovability(bool *isRemovable)
{
	if (isRemovable) *isRemovable = false;
	return kIOReturnSuccess;
}
IOReturn EvioBlkDisk::reportWriteProtection(bool *isWriteProtected)
{
	if (isWriteProtected) *isWriteProtected = fReadOnly;
	return kIOReturnSuccess;
}

#define super IOEthernetController
OSDefineMetaClassAndStructors(EvioNetDriver, IOEthernetController)

bool EvioNetDriver::start(IOService *provider)
{
	if (!super::start(provider))
		return false;
	fCtx = (EvHalCtx *)IOMalloc(sizeof(EvHalCtx));
	if (!fCtx)
		return false;
	memset(fCtx, 0, sizeof(*fCtx));
	fCtx->pci = OSDynamicCast(IOPCIDevice, provider);
	if (!fCtx->pci) {
		IOFree(fCtx, sizeof(EvHalCtx));
		return false;
	}
	fCtx->pci->retain();
	if (!fCtx->pci->open(this)) {
		fCtx->pci->release();
		IOFree(fCtx, sizeof(EvHalCtx));
		return false;
	}
	fInst = -1;
	fInterface = NULL;
	fEnabled = false;
	fPortEnabled = 0;
	for (int i = 0; i < kMaxPorts; i++)
		fPorts[i] = NULL;
	struct BarMap bars;
	memset(&bars, 0, sizeof(bars));
	if (ev_dev_on(fCtx, &bars, 0x1041) != 0) {
		fCtx->pci->close(this);
		fCtx->pci->release();
		IOFree(fCtx, sizeof(EvHalCtx));
		return false;
	}
	fCtx->lock = IORecursiveLockAlloc();
	ev_hal_init_ctx(fCtx);
	IORecursiveLockLock(fCtx->lock);
	fInst = virtio_net_alloc_inst();
	if (fInst >= 0 && virtio_net_init_pci_inst(fInst, &fCtx->hal, &bars) != 0) {
		virtio_net_free_inst(fInst);
		fInst = -1;
	}
	if (fInst >= 0) {
		uint8_t mac[6];
		if (virtio_net_mac_inst(fInst, mac) != 0 ||
		    (mac[0] == 0 && mac[1] == 0 && mac[2] == 0 && mac[3] == 0 && mac[4] == 0 && mac[5] == 0)) {
			mac[0] = 0x52; mac[1] = 0x54; mac[2] = 0x00;
			mac[3] = 0x12; mac[4] = 0x34; mac[5] = 0x40;
		}
		memcpy(fMAC.bytes, mac, 6);
	}
	IORecursiveLockUnlock(fCtx->lock);
	if (fInst < 0)
		return false;

	OSDictionary *dict = OSDictionary::withCapacity(1);
	IONetworkMedium *medium = IONetworkMedium::medium(kIOMediumEthernetAuto | kIOMediumOptionFullDuplex,
	    1000000000ULL);
	if (dict && medium && IONetworkMedium::addMedium(dict, medium) &&
	    publishMediumDictionary(dict) && setCurrentMedium(medium)) {
		// ok
	}
	if (medium) medium->release();
	if (dict) dict->release();

	if (!attachInterface((IONetworkInterface **)&fInterface, true)) {
		ev_report("evio-net%d: attachInterface failed\n", fInst);
		return false;
	}
	fWorkLoop = getWorkLoop();
	fTimer = IOTimerEventSource::timerEventSource(this, &EvioNetDriver::pollTimerAction);
	if (fWorkLoop && fTimer)
		fWorkLoop->addEventSource(fTimer);
	setLinkStatus(kIONetworkLinkValid | kIONetworkLinkActive, getCurrentMedium());
	registerService();
	sNetDriver = this;
	ev_report("evio-net%d: mac=%02x:%02x:%02x:%02x:%02x:%02x\n", fInst,
	    fMAC.bytes[0], fMAC.bytes[1], fMAC.bytes[2], fMAC.bytes[3], fMAC.bytes[4], fMAC.bytes[5]);
	return true;
}

void EvioNetDriver::stop(IOService *provider)
{
	if (sNetDriver == this)
		sNetDriver = NULL;
	for (int i = 1; i < kMaxPorts; i++) {
		if (fPorts[i]) {
			fPorts[i]->terminate();
			fPorts[i]->release();
			fPorts[i] = NULL;
		}
	}
	if (fTimer) {
		fTimer->cancelTimeout();
		if (fWorkLoop)
			fWorkLoop->removeEventSource(fTimer);
		fTimer->release();
		fTimer = NULL;
	}
	if (fInterface) {
		detachInterface(fInterface, true);
		fInterface->release();
		fInterface = NULL;
	}
	if (fCtx && fCtx->lock)
		IORecursiveLockLock(fCtx->lock);
	if (fInst >= 0) {
		virtio_net_shutdown_inst(fInst);
		fInst = -1;
	}
	if (fCtx && fCtx->lock)
		IORecursiveLockUnlock(fCtx->lock);
	super::stop(provider);
}

void EvioNetDriver::free()
{
	if (fCtx) {
		if (fCtx->pci) fCtx->pci->release();
		for (int i = 0; i < 6; i++)
			if (fCtx->maps[i]) fCtx->maps[i]->release();
		IOFree(fCtx, sizeof(EvHalCtx));
		fCtx = NULL;
	}
	super::free();
}

void EvioNetDriver::pollTimerAction(OSObject *owner, IOTimerEventSource *sender)
{
	EvioNetDriver *self = OSDynamicCast(EvioNetDriver, owner);
	if (!self) return;
	self->pollReceive();
	if ((self->fEnabled || self->fPortEnabled > 0) && sender)
		sender->setTimeoutMS(5);
}

void EvioNetDriver::pollReceive()
{
	uint8_t frame[2048];
	bool got = false;
	for (;;) {
		IORecursiveLockLock(fCtx->lock);
		int n = virtio_net_rx_inst(fInst, frame, sizeof(frame));
		IORecursiveLockUnlock(fCtx->lock);
		if (n <= 0)
			break;
		mbuf_t m = allocatePacket((UInt32)n);
		if (!m)
			continue;
		if (mbuf_copyback(m, 0, (size_t)n, frame, MBUF_WAITOK) == 0) {
			mbuf_pkthdr_setlen(m, (size_t)n);
			mbuf_setlen(m, (size_t)n);
		}
		EvioNetPort *dstPort = NULL;
		if (n >= 6) {
			for (int i = 1; i < kMaxPorts; i++) {
				if (fPorts[i] && memcmp(fPorts[i]->macBytes(), frame, 6) == 0) {
					dstPort = fPorts[i];
					break;
				}
			}
		}
		if (dstPort) {
			dstPort->inputFrame(m);
		} else if (fInterface) {
			fInterface->inputPacket(m, (UInt32)n, IONetworkInterface::kInputOptionQueuePacket);
			got = true;
		}
	}
	if (got && fInterface)
		fInterface->flushInputQueue();
}

int EvioNetDriver::txFrame(const UInt8 *frame, size_t len)
{
	if (fInst < 0 || !fCtx)
		return -19;
	IORecursiveLockLock(fCtx->lock);
	int rc = virtio_net_tx_inst(fInst, frame, len);
	IORecursiveLockUnlock(fCtx->lock);
	return rc;
}

void EvioNetDriver::portActiveChanged(int delta)
{
	fPortEnabled += delta;
	if (fPortEnabled < 0)
		fPortEnabled = 0;
	if (fTimer) {
		if (fEnabled || fPortEnabled > 0)
			fTimer->setTimeoutMS(5);
		else
			fTimer->cancelTimeout();
	}
}

bool EvioNetDriver::addPort(UInt32 port, const UInt8 *mac)
{
	if (port == 0 || port >= (UInt32)kMaxPorts || !mac || fInst < 0)
		return false;
	if (fPorts[port])
		return false;
	EvioNetPort *p = new EvioNetPort;
	if (!p || !p->initWithParent(this, port, mac)) {
		if (p) p->release();
		return false;
	}
	if (!p->attach(this) || !p->start(this)) {
		p->release();
		return false;
	}
	/* Publish the child controller so IONetworkStack binds its IONetworkInterface
	 * to a BSD ifnet (the parent does the same in its start). */
	p->registerService();
	fPorts[port] = p;
	ev_report("evio-net: PORT_ADD id=%u mac=%02x:%02x:%02x:%02x:%02x:%02x\n",
	    (unsigned)port, mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
	return true;
}

bool EvioNetDriver::removePort(UInt32 port)
{
	if (port == 0 || port >= (UInt32)kMaxPorts)
		return false;
	EvioNetPort *p = fPorts[port];
	if (!p)
		return false;
	fPorts[port] = NULL;
	p->terminate();
	p->release();
	ev_report("evio-net: PORT_REMOVE id=%u\n", (unsigned)port);
	return true;
}

IOReturn EvioNetDriver::enable(IONetworkInterface *interface)
{
	(void)interface;
	if (fEnabled)
		return kIOReturnSuccess;
	fEnabled = true;
	if (fTimer)
		fTimer->setTimeoutMS(5);
	return kIOReturnSuccess;
}

IOReturn EvioNetDriver::disable(IONetworkInterface *interface)
{
	(void)interface;
	if (!fEnabled)
		return kIOReturnSuccess;
	fEnabled = false;
	if (fTimer && fPortEnabled <= 0)
		fTimer->cancelTimeout();
	return kIOReturnSuccess;
}

UInt32 EvioNetDriver::outputPacket(mbuf_t m, void *param)
{
	(void)param;
	size_t pktLen = mbuf_pkthdr_len(m);
	if (pktLen == 0 || pktLen > 1514) {
		freePacket(m);
		return kIOReturnOutputDropped;
	}
	uint8_t frame[1518];
	if (mbuf_copydata(m, 0, pktLen, frame) != 0) {
		freePacket(m);
		return kIOReturnOutputDropped;
	}
	freePacket(m);
	IORecursiveLockLock(fCtx->lock);
	int rc = virtio_net_tx_inst(fInst, frame, pktLen);
	IORecursiveLockUnlock(fCtx->lock);
	return rc < 0 ? kIOReturnOutputDropped : kIOReturnOutputSuccess;
}

IOReturn EvioNetDriver::getHardwareAddress(IOEthernetAddress *addr)
{
	if (!addr)
		return kIOReturnBadArgument;
	*addr = fMAC;
	return kIOReturnSuccess;
}
IOReturn EvioNetDriver::setPromiscuousMode(bool active) { (void)active; return kIOReturnSuccess; }
IOReturn EvioNetDriver::setMulticastMode(bool active) { (void)active; return kIOReturnSuccess; }
IOReturn EvioNetDriver::setMulticastList(IOEthernetAddress *addrs, UInt32 count)
{
	(void)addrs; (void)count;
	return kIOReturnSuccess;
}
const OSString *EvioNetDriver::newVendorString() const { return OSString::withCString("Easy Hypervisor"); }
const OSString *EvioNetDriver::newModelString() const { return OSString::withCString("evio-net"); }
IOOutputQueue *EvioNetDriver::createOutputQueue() { return NULL; }

OSDefineMetaClassAndStructors(EvioNetPort, IOEthernetController)

bool EvioNetPort::initWithParent(EvioNetDriver *parent, UInt32 id, const UInt8 *mac)
{
	if (!parent || !mac)
		return false;
	if (!init(NULL))
		return false;
	fParent = parent;
	fPortId = id;
	memset(fMAC.bytes, 0, sizeof(fMAC.bytes));
	memcpy(fMAC.bytes, mac, 6);
	fInterface = NULL;
	fEnabled = false;
	char nm[32];
	snprintf(nm, sizeof(nm), "evio-net-port%u", (unsigned)id);
	setName(nm);
	return true;
}

bool EvioNetPort::start(IOService *provider)
{
	if (!super::start(provider))
		return false;
	if (!fParent || !fParent->ctx()) {
		super::stop(provider);
		return false;
	}
	OSDictionary *dict = OSDictionary::withCapacity(1);
	IONetworkMedium *medium = IONetworkMedium::medium(kIOMediumEthernetAuto | kIOMediumOptionFullDuplex,
	    1000000000ULL);
	if (dict && medium && IONetworkMedium::addMedium(dict, medium) &&
	    publishMediumDictionary(dict) && setCurrentMedium(medium)) {
		// ok
	}
	if (medium) medium->release();
	if (dict) dict->release();
	if (!attachInterface((IONetworkInterface **)&fInterface, true)) {
		ev_report("evio-net: port%u attachInterface failed\n", (unsigned)fPortId);
		return false;
	}
	setLinkStatus(kIONetworkLinkValid | kIONetworkLinkActive, getCurrentMedium());
	registerService();
	return true;
}

void EvioNetPort::stop(IOService *provider)
{
	if (fInterface) {
		detachInterface(fInterface, true);
		fInterface->release();
		fInterface = NULL;
	}
	super::stop(provider);
}

void EvioNetPort::free()
{
	fParent = NULL;
	super::free();
}

IOReturn EvioNetPort::enable(IONetworkInterface *interface)
{
	(void)interface;
	if (fEnabled)
		return kIOReturnSuccess;
	fEnabled = true;
	if (fParent)
		fParent->portActiveChanged(1);
	return kIOReturnSuccess;
}

IOReturn EvioNetPort::disable(IONetworkInterface *interface)
{
	(void)interface;
	if (!fEnabled)
		return kIOReturnSuccess;
	fEnabled = false;
	if (fParent)
		fParent->portActiveChanged(-1);
	return kIOReturnSuccess;
}

UInt32 EvioNetPort::outputPacket(mbuf_t m, void *param)
{
	(void)param;
	if (!fParent || !fEnabled) {
		freePacket(m);
		return kIOReturnOutputDropped;
	}
	size_t pktLen = mbuf_pkthdr_len(m);
	if (pktLen == 0 || pktLen > 1514) {
		freePacket(m);
		return kIOReturnOutputDropped;
	}
	uint8_t frame[1518];
	if (mbuf_copydata(m, 0, pktLen, frame) != 0) {
		freePacket(m);
		return kIOReturnOutputDropped;
	}
	freePacket(m);
	int rc = fParent->txFrame(frame, pktLen);
	return rc < 0 ? kIOReturnOutputDropped : kIOReturnOutputSuccess;
}

IOReturn EvioNetPort::getHardwareAddress(IOEthernetAddress *addr)
{
	if (!addr)
		return kIOReturnBadArgument;
	*addr = fMAC;
	return kIOReturnSuccess;
}
IOReturn EvioNetPort::setPromiscuousMode(bool active) { (void)active; return kIOReturnSuccess; }
IOReturn EvioNetPort::setMulticastMode(bool active) { (void)active; return kIOReturnSuccess; }
IOReturn EvioNetPort::setMulticastList(IOEthernetAddress *addrs, UInt32 count)
{
	(void)addrs; (void)count;
	return kIOReturnSuccess;
}
const OSString *EvioNetPort::newVendorString() const { return OSString::withCString("Easy Hypervisor"); }
const OSString *EvioNetPort::newModelString() const { return OSString::withCString("evio-net"); }
IOOutputQueue *EvioNetPort::createOutputQueue() { return NULL; }

void EvioNetPort::inputFrame(mbuf_t m)
{
	if (fInterface) {
		fInterface->inputPacket(m, (UInt32)mbuf_pkthdr_len(m),
		    IONetworkInterface::kInputOptionQueuePacket);
		fInterface->flushInputQueue();
	}
}

#ifndef EVCORE_NO_GPU
#undef super
#define super IOFramebuffer
OSDefineMetaClassAndStructors(EvioGpu, IOFramebuffer)

/* The mode list is static and identical for every EvioGpu instance; mode IDs are
 * the 1-based index into this table. The host's current GET_DISPLAY_INFO size
 * is added if it is not already in the standard list (handled in start()). */
static const EvioGpuMode sGpuModes[] = {
	{ 640, 480 }, { 800, 600 }, { 1024, 768 }, { 1280, 720 }, { 1280, 800 },
	{ 1280, 1024 }, { 1366, 768 }, { 1440, 900 }, { 1600, 900 }, { 1680, 1050 },
	{ 1920, 1080 }, { 1920, 1200 }, { 2560, 1440 }, { 3840, 2160 },
};
static const uint32_t sGpuModeCount = (uint32_t)(sizeof(sGpuModes) / sizeof(sGpuModes[0]));

static bool evio_gpu_mode_size(const EvioGpuMode *modes, uint32_t count, IODisplayModeID mode,
    uint32_t *w, uint32_t *h)
{
	if (mode < 1 || mode > count)
		return false;
	if (w) *w = modes[mode - 1].width;
	if (h) *h = modes[mode - 1].height;
	return true;
}

/* Build fModes[] from the standard list plus the current fWidth/fHeight if the
 * host selected a size that is not in it. Keeps ordering by pixel count. */
static uint32_t evio_gpu_build_modes(EvioGpuMode *out, uint32_t cap, uint32_t hostW, uint32_t hostH)
{
	uint32_t n = 0;
	bool have = false;
	for (uint32_t i = 0; i < sGpuModeCount && n < cap; i++) {
		out[n++] = sGpuModes[i];
		if (sGpuModes[i].width == hostW && sGpuModes[i].height == hostH)
			have = true;
	}
	if (!have && hostW && hostH && n < cap) {
		uint32_t at = n;
		while (at > 0 &&
		    (uint64_t)out[at - 1].width * out[at - 1].height > (uint64_t)hostW * hostH) {
			out[at] = out[at - 1];
			at--;
		}
		out[at].width = (uint16_t)hostW;
		out[at].height = (uint16_t)hostH;
		n++;
	}
	return n;
}

static IODisplayModeID evio_gpu_find_mode(const EvioGpuMode *modes, uint32_t count,
    uint32_t w, uint32_t h)
{
	for (uint32_t i = 0; i < count; i++)
		if (modes[i].width == w && modes[i].height == h)
			return (IODisplayModeID)(i + 1);
	return 1;
}

void EvioGpu::publishModes(EvioGpu *gpu)
{
	if (gpu)
		PDDisplayModesPublish(gpu);
}

/* Re-create the 2D resource at width x height and bind scanout 0 to it. */
int EvioGpu::resizeDisplay(uint32_t width, uint32_t height)
{
	if (!fRunning || !fCtx || !fCtx->pci)
		return -19;
	if (width == 0 || height == 0 || width > 4096 || height > 4096)
		return -22;
	if (width == fWidth && height == fHeight)
		return 0;
	fModeChanging = true;
	IORecursiveLockLock(sCoreLock);
	IOPCIDevice *savedPci = ev_pci_push(fCtx->pci);
	int32_t rc = virtio_gpu_resize(width, height);
	if (rc == 0) {
		fWidth = virtio_gpu_width();
		fHeight = virtio_gpu_height();
		fStride = virtio_gpu_stride();
		fPhys = 0;
		if (fBandHash)
			IOFree(fBandHash, fBandCount * sizeof(uint64_t));
		if (fBandDirty)
			IOFree(fBandDirty, fBandCount);
		fBandCount = (fHeight + 15) / 16;
		fBandHash = (uint64_t *)IOMalloc(fBandCount * sizeof(uint64_t));
		fBandDirty = (uint8_t *)IOMalloc(fBandCount);
		if (fBandHash)
			memset(fBandHash, 0, fBandCount * sizeof(uint64_t));
		if (fBandDirty)
			memset(fBandDirty, 0, fBandCount);
		fModeID = evio_gpu_find_mode(fModes, fModeCount, fWidth, fHeight);
	}
	ev_pci_pop(savedPci);
	IORecursiveLockUnlock(sCoreLock);
	fModeChanging = false;
	return rc;
}

void EvioGpu::applyExternalResize(uint32_t width, uint32_t height)
{
	if (resizeDisplay(width, height) == 0) {
		ev_report("evio-gpu: external resize -> %ux%u mode=%u\n",
		    fWidth, fHeight, (unsigned)fModeID);
		deliverFramebufferNotification(kIOFBNotifyDisplayModeDidChange);
	}
}

IOService *EvioGpu::probe(IOService *provider, SInt32 *score)
{
	if (provider && !provider->getProperty("AAPL,iokit-ignore-ndrv"))
		provider->setProperty("AAPL,iokit-ignore-ndrv", kOSBooleanTrue);
	if (score)
		*score = 100000;
	return this;
}

static void evio_gpu_flush_thread(void *arg, wait_result_t)
{
	EvioGpu *gpu = (EvioGpu *)arg;
	IOSleep(3000);
	for (;;) {
		gpu->vblTick();
		IOSleep(16);
	}
}

bool EvioGpu::start(IOService *provider)
{
	IOPCIDevice *pci = OSDynamicCast(IOPCIDevice, provider);
	if (!pci)
		return false;
	/* probe() already sets AAPL,iokit-ignore-ndrv so IONDRVFramebuffer
	 * stays away from this PCI function; keep it as a safety net. */
	if (!provider->getProperty("AAPL,iokit-ignore-ndrv"))
		provider->setProperty("AAPL,iokit-ignore-ndrv", kOSBooleanTrue);
	if (!getProperty(kIOFBDependentIDKey)) {
		uint64_t dependentID = provider->getRegistryEntryID();
		OSNumber *number = OSNumber::withNumber(dependentID, 64);
		if (number) {
			setProperty(kIOFBDependentIDKey, number);
			number->release();
		}
	}
	if (!super::start(provider))
		return false;
	fRunning = false;
	fCtx = (EvHalCtx *)IOMalloc(sizeof(EvHalCtx));
	if (!fCtx)
		return false;
	memset(fCtx, 0, sizeof(*fCtx));
	fCtx->pci = pci;
	pci->retain();
	if (!pci->open(this)) {
		pci->release();
		IOFree(fCtx, sizeof(EvHalCtx));
		fCtx = NULL;
		return false;
	}
	struct BarMap bars;
	memset(&bars, 0, sizeof(bars));
	if (ev_dev_on(fCtx, &bars, 0x1050) != 0)
		return false;
	IORecursiveLockLock(sCoreLock);
	IOPCIDevice *savedPci = ev_pci_push(pci);
	int32_t rc = virtio_gpu_init_pci(&sEvHal, &bars);
	uint32_t disp_x = 0, disp_y = 0;
	if (rc == 0) {
		virtio_gpu_display_info(&disp_x, &disp_y, &fWidth, &fHeight);
		if (fWidth == 0 || fHeight == 0) { fWidth = 1024; fHeight = 768; }
		if (virtio_gpu_framebuffer_init(fWidth, fHeight) != 0) {
			virtio_gpu_shutdown();
			rc = -1;
		} else {
			fWidth = virtio_gpu_width();
			fHeight = virtio_gpu_height();
			fStride = virtio_gpu_stride();
			fRunning = true;
		}
	}
	ev_pci_pop(savedPci);
	IORecursiveLockUnlock(sCoreLock);
	if (!fRunning) {
		ev_report("gpu id=1050 init=%d -> EvioGpu FAIL\n", (int)rc);
		return false;
	}
	fBandCount = (fHeight + 15) / 16;
	fBandHash = (uint64_t *)IOMalloc(fBandCount * sizeof(uint64_t));
	fBandDirty = (uint8_t *)IOMalloc(fBandCount);
	if (fBandHash)
		memset(fBandHash, 0, fBandCount * sizeof(uint64_t));
	if (fBandDirty)
		memset(fBandDirty, 0, fBandCount);
	fModeCount = evio_gpu_build_modes(fModes, 16, fWidth, fHeight);
	fModeID = evio_gpu_find_mode(fModes, fModeCount, fWidth, fHeight);
	fModeChanging = false;
	sGpu = this;
	fFlushStop = false;
	fFlushThread = NULL;
	thread_t th = NULL;
	if (kernel_thread_start(evio_gpu_flush_thread, this, &th) == KERN_SUCCESS) {
		fFlushThread = th;
		thread_deallocate(th);
	}
	ev_report("gpu id=1050 init=0 mode=%ux%u stride=%u phys=%llx -> EvioGpu registered\n",
	    fWidth, fHeight, fStride, (unsigned long long)fPhys);
	/* Render proof: clear the framebuffer to a known colour, draw a red rectangle and
	 * flush it to the host so /api/screen.png shows the actual pixels. */
	{
		IORecursiveLockLock(sCoreLock);
		IOPCIDevice *savedPci = ev_pci_push(fCtx ? fCtx->pci : NULL);
		virtio_gpu_clear(0x10, 0x20, 0x30, 0xff);
		/* API order is (b,g,r,a): red = 0x00,0x00,0xff */
		virtio_gpu_fill_rect(8, 8, 64, 32, 0x00, 0x00, 0xff, 0xff);
		int32_t flush_rc = virtio_gpu_flush();
		ev_pci_pop(savedPci);
		IORecursiveLockUnlock(sCoreLock);
		ev_report("gpu id=1050 disp=%ux%u fb=%ux%u flush=%d -> GPU_TEST %s\n",
		    disp_x, disp_y, fWidth, fHeight, (int)flush_rc, flush_rc == 0 ? "PASS" : "FAIL");
	}
	publishModes(this);
	return true;
}

void EvioGpu::stop(IOService *provider)
{
	fFlushStop = true;
	if (sGpu == this)
		sGpu = NULL;
	if (fBandHash) {
		IOFree(fBandHash, fBandCount * sizeof(uint64_t));
		fBandHash = NULL;
	}
	if (fBandDirty) {
		IOFree(fBandDirty, fBandCount);
		fBandDirty = NULL;
	}
	if (fRunning) {
		IORecursiveLockLock(sCoreLock);
		IOPCIDevice *savedPci = ev_pci_push(fCtx ? fCtx->pci : NULL);
		virtio_gpu_shutdown();
		ev_pci_pop(savedPci);
		IORecursiveLockUnlock(sCoreLock);
		fRunning = false;
	}
	if (fCtx) {
		if (fCtx->pci) fCtx->pci->release();
		for (int i = 0; i < 6; i++)
			if (fCtx->maps[i]) fCtx->maps[i]->release();
		IOFree(fCtx, sizeof(EvHalCtx));
		fCtx = NULL;
	}
	super::stop(provider);
}

IOReturn EvioGpu::enableController(void) { return kIOReturnSuccess; }
const char *EvioGpu::getPixelFormats(void) { return IO32BitDirectPixels; }
IOItemCount EvioGpu::getDisplayModeCount(void) { return fModeCount; }
IOReturn EvioGpu::getDisplayModes(IODisplayModeID *allDisplayModes)
{
	for (uint32_t i = 0; i < fModeCount; i++)
		allDisplayModes[i] = (IODisplayModeID)(i + 1);
	return kIOReturnSuccess;
}
IOReturn EvioGpu::getInformationForDisplayMode(IODisplayModeID displayMode, IODisplayModeInformation *info)
{
	uint32_t w = 0, h = 0;
	if (!info || !evio_gpu_mode_size(fModes, fModeCount, displayMode, &w, &h))
		return kIOReturnUnsupportedMode;
	bzero(info, sizeof(*info));
	info->nominalWidth = w;
	info->nominalHeight = h;
	info->refreshRate = 60 << 16;
	info->maxDepthIndex = 0;
	return kIOReturnSuccess;
}
UInt64 EvioGpu::getPixelFormatsForDisplayMode(IODisplayModeID, IOIndex) { return 0; }
IOReturn EvioGpu::getPixelInformation(IODisplayModeID displayMode, IOIndex depth, IOPixelAperture aperture, IOPixelInformation *info)
{
	uint32_t w = 0, h = 0;
	if (depth != 0 || aperture != kIOFBSystemAperture || !info ||
	    !evio_gpu_mode_size(fModes, fModeCount, displayMode, &w, &h))
		return kIOReturnUnsupportedMode;
	bzero(info, sizeof(*info));
	info->activeWidth = w;
	info->activeHeight = h;
	info->bytesPerRow = w * 4;
	info->bytesPerPlane = 0;
	strlcpy(info->pixelFormat, IO32BitDirectPixels, sizeof(info->pixelFormat));
	info->pixelType = kIORGBDirectPixels;
	info->componentMasks[0] = 0x00ff0000;
	info->componentMasks[1] = 0x0000ff00;
	info->componentMasks[2] = 0x000000ff;
	info->bitsPerPixel = 32;
	info->componentCount = 3;
	info->bitsPerComponent = 8;
	return kIOReturnSuccess;
}
IOReturn EvioGpu::getCurrentDisplayMode(IODisplayModeID *displayMode, IOIndex *depth)
{
	if (displayMode) *displayMode = fModeID ? fModeID : 1;
	if (depth) *depth = 0;
	return kIOReturnSuccess;
}
IOReturn EvioGpu::setDisplayMode(IODisplayModeID displayMode, IOIndex depth)
{
	uint32_t w = 0, h = 0;
	if (depth != 0 || !evio_gpu_mode_size(fModes, fModeCount, displayMode, &w, &h))
		return kIOReturnUnsupportedMode;
	if (w == fWidth && h == fHeight) {
		fModeID = displayMode;
		return kIOReturnSuccess;
	}
	if (resizeDisplay(w, h) != 0) {
		ev_report("evio-gpu: setDisplayMode %ux%u failed\n", w, h);
		return kIOReturnIOError;
	}
	fModeID = displayMode;
	ev_report("evio-gpu: setDisplayMode mode=%u %ux%u stride=%u\n",
	    (unsigned)displayMode, fWidth, fHeight, fStride);
	return kIOReturnSuccess;
}
IOReturn EvioGpu::getStartupDisplayMode(IODisplayModeID *displayMode, IOIndex *depth)
{
	return getCurrentDisplayMode(displayMode, depth);
}
IOReturn EvioGpu::setStartupDisplayMode(IODisplayModeID displayMode, IOIndex depth)
{
	return setDisplayMode(displayMode, depth);
}
IODeviceMemory *EvioGpu::getApertureRange(IOPixelAperture aperture)
{
	if (aperture != kIOFBSystemAperture)
		return NULL;
	uint64_t phys = fPhys;
	if (phys == 0) {
		IORecursiveLockLock(sCoreLock);
		uint8_t *fb = virtio_gpu_framebuffer();
		if (fb) {
			EvDmaAlloc *a = NULL;
			for (int i = 0; i < sGndma; i++)
				if (sGdma[i].virt == fb) { a = &sGdma[i]; break; }
			if (a) { fPhys = (uint64_t)a->phys; phys = fPhys; }
		}
		IORecursiveLockUnlock(sCoreLock);
	}
	if (phys == 0)
		return NULL;
	return IODeviceMemory::withRange((IOPhysicalAddress)phys, (IOPhysicalLength)(fStride * fHeight));
}
IODeviceMemory *EvioGpu::getVRAMRange(void) { return getApertureRange(kIOFBSystemAperture); }
void EvioGpu::hideCursor(void) {}
void EvioGpu::showCursor(IOGPoint *, int) {}
void EvioGpu::moveCursor(IOGPoint *, int) {}
void EvioGpu::flushTick(void)
{
	static uint32_t changes;
	if (!fRunning || fFlushStop || fModeChanging || !fCtx || !fCtx->pci)
		return;
	uint8_t *fb = virtio_gpu_framebuffer();
	if (!fb || !fBandHash || !fBandDirty)
		return;
	const uint32_t band_h = 16;
	const uint32_t stride = fStride;
	uint32_t dirty_bands = 0;
	for (uint32_t b = 0; b < fBandCount; b++) {
		uint32_t y0 = b * band_h;
		uint32_t y1 = y0 + band_h;
		if (y1 > fHeight)
			y1 = fHeight;
		uint64_t h = 1469598103934665603ULL;
		const uint8_t *p = fb + (size_t)y0 * stride;
		size_t n = (size_t)(y1 - y0) * stride;
		for (size_t i = 0; i < n; i += 8) {
			uint64_t v;
			memcpy(&v, p + i, 8);
			h = (h ^ v) * 1099511628211ULL;
		}
		if (h != fBandHash[b]) {
			fBandHash[b] = h;
			fBandDirty[b] = 1;
			dirty_bands++;
		} else {
			fBandDirty[b] = 0;
		}
	}
	if (!dirty_bands)
		return;
	IORecursiveLockLock(sCoreLock);
	IOPCIDevice *savedPci = ev_pci_push(fCtx->pci);
	/* Coalesce adjacent dirty bands into row ranges: a small update
	 * (cursor, clock, menu) sends a small rect instead of the full frame. */
	for (uint32_t b = 0; b < fBandCount; ) {
		if (!fBandDirty[b]) { b++; continue; }
		uint32_t b0 = b;
		while (b < fBandCount && fBandDirty[b]) b++;
		uint32_t y0 = b0 * band_h;
		uint32_t y1 = b * band_h;
		if (y1 > fHeight) y1 = fHeight;
		virtio_gpu_flush_rect(0, y0, fWidth, y1 - y0);
	}
	ev_pci_pop(savedPci);
	IORecursiveLockUnlock(sCoreLock);
	changes++;
	if (changes == 1 || (changes % 300) == 0)
		ev_report("evio-gpu: flush changes=%u bands=%u\n", changes, dirty_bands);
}

IOReturn EvioGpu::setAttribute(IOSelect attribute, uintptr_t value)
{
	return super::setAttribute(attribute, value);
}
IOReturn EvioGpu::getAttribute(IOSelect attribute, uintptr_t *value)
{
	return super::getAttribute(attribute, value);
}
IOReturn EvioGpu::setAttributeForConnection(IOIndex connectIndex, IOSelect attribute, uintptr_t value)
{
	return super::setAttributeForConnection(connectIndex, attribute, value);
}
IOReturn EvioGpu::getAttributeForConnection(IOIndex connectIndex, IOSelect attribute, uintptr_t *value)
{
	return super::getAttributeForConnection(connectIndex, attribute, value);
}
IOReturn EvioGpu::registerForInterruptType(IOSelect interruptType, IOFBInterruptProc proc, OSObject *target, void *ref, void **interruptRef)
{
	if (interruptType != kIOFBVBLInterruptType || !interruptRef)
		return kIOReturnUnsupported;
	fVblProc = proc;
	fVblTarget = target;
	fVblRef = ref;
	*interruptRef = (void *)&fVblProc;
	ev_report("evio-gpu: VBL registered\n");
	return kIOReturnSuccess;
}

IOReturn EvioGpu::unregisterInterrupt(void *interruptRef)
{
	if (interruptRef != (void *)&fVblProc)
		return kIOReturnBadArgument;
	fVblProc = NULL;
	fVblTarget = NULL;
	fVblRef = NULL;
	return kIOReturnSuccess;
}

IOReturn EvioGpu::setInterruptState(void *interruptRef, UInt32 state)
{
	if (interruptRef != (void *)&fVblProc)
		return kIOReturnBadArgument;
	return kIOReturnSuccess;
}

void EvioGpu::vblTick(void)
{
	if (!fVblProc)
		return;
	flushTick();
	fVblProc(fVblTarget, fVblRef);
}

void EvioGpu::flushCursor(void)
{
	super::flushCursor();
}

void EvioGpu::getBoundingRect(IOGBounds **bounds)
{
	static IOGBounds b = { 0, 0, 0, 0 };
	b.maxx = (SInt16)(fWidth ? fWidth - 1 : 0);
	b.maxy = (SInt16)(fHeight ? fHeight - 1 : 0);
	if (bounds) *bounds = &b;
}

#endif
#undef super
#define super IOHIKeyboard
OSDefineMetaClassAndStructors(EvKeyboard, IOHIKeyboard)

bool EvKeyboard::init(OSDictionary *dict)
{
	if (!super::init(dict))
		return false;
	fStop = false;
	fThread = NULL;
	fRunning = false;
	return true;
}

bool EvKeyboard::start(IOService *provider)
{
	if (!super::start(provider))
		return false;
	setProperty("Transport", "virtio");
	fStop = false;
	fThread = NULL;
	fRunning = true;
	ev_report("virtio-input registered as native IOHIKeyboard\n");
	return true;
}

extern "C" {
void _Z22PDHIDPushKeyboardEventhb(unsigned char usage, bool down);
void _Z26PDHIDPublishKeyboardDevicev(void);
}

void EvKeyboard::stop(IOService *provider)
{
	fStop = true;
	fRunning = false;
	super::stop(provider);
}

const unsigned char *EvKeyboard::defaultKeymapOfLength(UInt32 *length)
{
	*length = sizeof(gPDHIDUSAKeyMap);
	return gPDHIDUSAKeyMap;
}

UInt32 EvKeyboard::maxKeyCodes() { return NX_NUMKEYCODES; }
UInt32 EvKeyboard::deviceType() { return NX_EVS_DEVICE_TYPE_KEYBOARD; }
UInt32 EvKeyboard::interfaceID() { return NX_EVS_DEVICE_INTERFACE_ADB; }
IOHIDKind EvKeyboard::hidKind() { return kHIKeyboardDevice; }

void EvKeyboard::injectKey(unsigned adb, bool down)
{
	AbsoluteTime now;
	clock_get_uptime(&now);
	dispatchKeyboardEvent(adb, down, now);
	/* Also feed PureDarwin's raw HID keyboard queue (/dev/usb_hid_kbd) and the
	 * kernel console path: map the ADB keycode back to a USB HID usage. */
	static const unsigned char usbToAdb[256] = {
		0xff,0xff,0xff,0xff,0x00,0x0b,0x08,0x02,0x0e,0x03,0x05,0x04,0x22,0x26,0x28,0x25,
		0x2e,0x2d,0x1f,0x23,0x0c,0x0f,0x01,0x11,0x20,0x09,0x0d,0x07,0x10,0x06,0x12,0x13,
		0x14,0x15,0x17,0x16,0x1a,0x1c,0x19,0x1d,0x24,0x35,0x33,0x30,0x31,0x1b,0x18,0x21,
		0x1e,0x2a,0x2a,0x29,0x27,0x32,0x2b,0x2f,0x2c,0x39,0x7a,0x78,0x63,0x76,0x60,0x61,
		0x62,0x64,0x65,0x6d,0x67,0x6f,0x69,0x6b,0x71,0x72,0x73,0x74,0x75,0x77,0x79,0x7c,
		0x7b,0x7d,0x7e,0x47,0x4b,0x43,0x4e,0x45,0x4c,0x53,0x54,0x55,0x56,0x57,0x58,0x59,
		0x5b,0x5c,0x52,0x41,0x0a,0x6e,0x7f,0x51,0x69,0x6b,0x71,0x6a,0x40,0x4f,0x50,0x5a,
	};
	unsigned usage = 0;
	if (adb < 0x70) {
		for (unsigned u = 0; u < 0x70; u++) {
			if (usbToAdb[u] == adb) { usage = u; break; }
		}
	} else if (adb >= 0x3b && adb <= 0x3e) {
		usage = 0xE0 + (adb - 0x3b);
	}
	if (usage) {
		_Z26PDHIDPublishKeyboardDevicev();
		_Z22PDHIDPushKeyboardEventhb((unsigned char)usage, down);
	}
}

extern "C" void thread_exit(void);

static void ev_input_poll_thread(void *arg, wait_result_t)
{
	EvKeyboard *kbd = (EvKeyboard *)arg;
	for (;;) {
		if (!kbd || kbd->fStop) {
			thread_exit();
			return;
		}
		IORecursiveLockLock(sCoreLock);
		for (int i = 0; i < 16; i++) {
			uint8_t ev[8];
			int r = virtio_input_read(ev);
			if (r != 1)
				break;
			UInt16 ty = (UInt16)(ev[0] | (ev[1] << 8));
			UInt16 code = (UInt16)(ev[2] | (ev[3] << 8));
			UInt32 val = (UInt32)(ev[4] | (ev[5] << 8) | (ev[6] << 16) | ((UInt32)ev[7] << 24));
			if (ty != 1)
				continue;
			bool down = val != 0;
			unsigned adb = code < 256 ? gEvLinuxToADB[code] : 0xff;
			if (adb == 0xff)
				continue;
			kbd->injectKey(adb, down);
		}
		IORecursiveLockUnlock(sCoreLock);
		IOSleep(2);
	}
}

/* Native virtio-balloon: a kernel thread follows the device config num_pages and
 * hands 4 KiB physical pages (PFNs) to the host via inflate/deflate. */
struct EvBalPage {
	IOBufferMemoryDescriptor *desc;
	IOPhysicalAddress phys;
};
static EvBalPage *sBalPages;
static int sBalNPages;
static volatile bool sBalStop;

static void ev_balloon_thread(void *arg, wait_result_t)
{
	(void)arg;
	const int maxpages = 8192;
	sBalPages = (EvBalPage *)IOMalloc(sizeof(EvBalPage) * maxpages);
	if (!sBalPages) {
		thread_exit();
		return;
	}
	memset(sBalPages, 0, sizeof(EvBalPage) * maxpages);
	sBalNPages = 0;
	sBalStop = false;
	for (;;) {
		if (sBalStop)
			break;
		IORecursiveLockLock(sCoreLock);
		(void)virtio_balloon_config_actual();
		uint32_t target = virtio_balloon_num_pages();
		uint32_t actual = virtio_balloon_actual();
		IORecursiveLockUnlock(sCoreLock);
		while (actual < target && sBalNPages < maxpages) {
			IOBufferMemoryDescriptor *desc = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
				kernel_task, kIODirectionInOut | kIOMemoryPhysicallyContiguous,
				(mach_vm_size_t)PAGE_SIZE, 0xFFFFFFFFULL);
			if (!desc)
				break;
			IOPhysicalAddress phys = desc->getPhysicalAddress();
			if (!phys) {
				desc->release();
				break;
			}
			uint32_t pfn = (uint32_t)(phys >> PAGE_SHIFT);
			IORecursiveLockLock(sCoreLock);
			int rc = virtio_balloon_inflate(&pfn, 1);
			IORecursiveLockUnlock(sCoreLock);
			if (rc != 1) {
				desc->release();
				break;
			}
			sBalPages[sBalNPages].desc = desc;
			sBalPages[sBalNPages].phys = phys;
			sBalNPages++;
			actual++;
		}
		while (actual > target && sBalNPages > 0) {
			EvBalPage *p = &sBalPages[sBalNPages - 1];
			uint32_t pfn = (uint32_t)(p->phys >> PAGE_SHIFT);
			IORecursiveLockLock(sCoreLock);
			int rc = virtio_balloon_deflate(&pfn, 1);
			IORecursiveLockUnlock(sCoreLock);
			if (rc != 1)
				break;
			if (p->desc)
				p->desc->release();
			p->desc = NULL;
			sBalNPages--;
			actual--;
		}
		IOSleep(100);
	}
	for (int i = sBalNPages - 1; i >= 0; i--) {
		EvBalPage *p = &sBalPages[i];
		uint32_t pfn = (uint32_t)(p->phys >> PAGE_SHIFT);
		IORecursiveLockLock(sCoreLock);
		(void)virtio_balloon_deflate(&pfn, 1);
		IORecursiveLockUnlock(sCoreLock);
		if (p->desc)
			p->desc->release();
	}
	sBalNPages = 0;
	if (sBalPages) {
		IOFree(sBalPages, sizeof(EvBalPage) * maxpages);
		sBalPages = NULL;
	}
	thread_exit();
}

#undef super
#define super IOAudioEngine
OSDefineMetaClassAndStructors(EvAudioEngine, IOAudioEngine)

bool EvAudioEngine::init(OSDictionary *properties)
{
	if (!super::init(properties))
		return false;
	fStop = false;
	fRunning = false;
	fThread = NULL;
	fStream = NULL;
	fSampleBuf = NULL;
	fSampleBufBytes = 0;
	fSampleFrames = 0;
	fPeriodFrames = 0;
	fCurrentFrame = 0;
	fStreamId = 0;
	fStarted = false;
	return true;
}

static void evaudio_poll_thread(void *arg, wait_result_t)
{
	EvAudioEngine *e = (EvAudioEngine *)arg;
	uint8_t *period = (uint8_t *)IOMalloc(32768);
	if (!period)
		thread_exit();
	for (;;) {
		if (!e || e->fStop) {
			IOFree(period, 32768);
			thread_exit();
		}
		if (e->fRunning && e->fSampleBuf && e->fPeriodFrames && e->fSampleBufBytes) {
			UInt32 frames = e->fPeriodFrames;
			UInt32 bytes = frames * 4; /* stereo S16 */
			UInt32 off = e->fCurrentFrame * 4;
			if (bytes > 32768)
				bytes = 32768;
			if (off + bytes <= e->fSampleBufBytes) {
				memcpy(period, (uint8_t *)e->fSampleBuf + off, bytes);
			} else {
				UInt32 first = e->fSampleBufBytes - off;
				memcpy(period, (uint8_t *)e->fSampleBuf + off, first);
				memcpy(period + first, e->fSampleBuf, bytes - first);
			}
			IORecursiveLockLock(sCoreLock);
			int rc = virtio_snd_pcm_write_inst(0, e->fStreamId, period, bytes);
			IORecursiveLockUnlock(sCoreLock);
			if (rc >= 0) {
				UInt32 nf = e->fCurrentFrame + frames;
				bool wrapped = false;
				if (e->fSampleFrames && nf >= e->fSampleFrames) {
					nf -= e->fSampleFrames;
					wrapped = true;
				}
				e->fCurrentFrame = nf;
				if (wrapped)
					e->takeTimeStamp(true, NULL);
				IOSleep(10);
				continue;
			}
		}
		IOSleep(2);
	}
}

bool EvAudioEngine::initHardware(IOService *provider)
{
	(void)provider;
	if (!super::initHardware(provider))
		return false;
	IOAudioStreamFormat fmt;
	memset(&fmt, 0, sizeof(fmt));
	fmt.fNumChannels = 2;
	fmt.fSampleFormat = kIOAudioStreamSampleFormatLinearPCM;
	fmt.fNumericRepresentation = kIOAudioStreamNumericRepresentationSignedInt;
	fmt.fBitDepth = 16;
	fmt.fBitWidth = 16;
	fmt.fAlignment = kIOAudioStreamAlignmentLowByte;
	fmt.fByteOrder = kIOAudioStreamByteOrderLittleEndian;
	fmt.fIsMixable = 1;
	fmt.fDriverTag = 0;
	IOAudioSampleRate rate;
	rate.whole = 48000;
	rate.fraction = 0;

	IOAudioStream *stream = new IOAudioStream;
	if (!stream)
		return false;
	if (!stream->initWithAudioEngine(this, kIOAudioStreamDirectionOutput, 1, "virtio-snd", NULL)) {
		stream->release();
		return false;
	}
	fStream = stream;
	stream->addAvailableFormat(&fmt, &rate, &rate, NULL, 0);
	if (fSampleBuf && fSampleBufBytes)
		stream->setSampleBuffer(fSampleBuf, fSampleBufBytes);
	stream->setFormat(&fmt, true);
	if (addAudioStream(stream) != kIOReturnSuccess) {
		stream->release();
		fStream = NULL;
		return false;
	}
	setNumSampleFramesPerBuffer(fSampleFrames);
	setSampleRate(&rate);
	setSampleLatency(fPeriodFrames);
	setDescription("Easy Hypervisor virtio-snd");
	fStop = false;
	thread_t th = NULL;
	if (kernel_thread_start(evaudio_poll_thread, this, &th) == KERN_SUCCESS) {
		fThread = th;
		thread_deallocate(th);
	}
	ev_report("virtio-snd engine: %u frames, %u Hz, 2 ch, 16-bit\n",
	    (unsigned)fSampleFrames, 48000u);
	return true;
}

void EvAudioEngine::free()
{
	fStop = true;
	fRunning = false;
	if (fStream) {
		fStream->release();
		fStream = NULL;
	}
	if (fSampleBuf) {
		IOFree(fSampleBuf, fSampleBufBytes);
		fSampleBuf = NULL;
	}
	super::free();
}

IOReturn EvAudioEngine::performAudioEngineStart()
{
	IORecursiveLockLock(sCoreLock);
	(void)virtio_snd_pcm_setup_inst(0, fStreamId, fSampleFrames * 4, fPeriodFrames * 4, 2, 5, 7);
	(void)virtio_snd_pcm_start_inst(0, fStreamId, 1);
	IORecursiveLockUnlock(sCoreLock);
	fCurrentFrame = 0;
	fRunning = true;
	fStarted = true;
	return kIOReturnSuccess;
}

IOReturn EvAudioEngine::performAudioEngineStop()
{
	fRunning = false;
	if (fStarted) {
		IORecursiveLockLock(sCoreLock);
		(void)virtio_snd_pcm_start_inst(0, fStreamId, 0);
		IORecursiveLockUnlock(sCoreLock);
		fStarted = false;
	}
	return kIOReturnSuccess;
}

UInt32 EvAudioEngine::getCurrentSampleFrame()
{
	return fCurrentFrame;
}

IOReturn EvAudioEngine::clipOutputSamples(const void *mixBuf, void *sampleBuf,
    UInt32 firstSampleFrame, UInt32 numSampleFrames,
    const IOAudioStreamFormat *streamFormat, IOAudioStream *audioStream)
{
	(void)streamFormat;
	(void)audioStream;
	const float *src = (const float *)mixBuf;
	int16_t *dst = (int16_t *)sampleBuf;
	UInt32 ch = 2;
	UInt32 start = firstSampleFrame * ch;
	UInt32 n = numSampleFrames * ch;
	for (UInt32 i = 0; i < n; i++) {
		float v = src[start + i];
		if (v > 1.0f) v = 1.0f;
		if (v < -1.0f) v = -1.0f;
		dst[start + i] = (int16_t)(v * 32767.0f);
	}
	return kIOReturnSuccess;
}

IOReturn EvAudioEngine::performFormatChange(IOAudioStream *audioStream,
    const IOAudioStreamFormat *newFormat,
    const IOAudioStreamFormatExtension *formatExtension,
    const IOAudioSampleRate *newSampleRate)
{
	(void)audioStream; (void)newFormat; (void)formatExtension; (void)newSampleRate;
	return kIOReturnSuccess;
}

IOReturn EvAudioEngine::performFormatChange(IOAudioStream *audioStream,
    const IOAudioStreamFormat *newFormat, const IOAudioSampleRate *newSampleRate)
{
	(void)audioStream; (void)newFormat; (void)newSampleRate;
	return kIOReturnSuccess;
}

#undef super
#define super IOAudioDevice
OSDefineMetaClassAndStructors(EvAudioDevice, IOAudioDevice)

bool EvAudioDevice::init(OSDictionary *properties)
{
	if (!super::init(properties))
		return false;
	fEngine = NULL;
	fCtx = NULL;
	fStreamId = 0;
	fRunning = false;
	return true;
}

bool EvAudioDevice::start(IOService *provider)
{
	IOPCIDevice *pci = OSDynamicCast(IOPCIDevice, provider);
	if (!pci)
		return false;
	if (!pci->open(this)) {
		if (!pci->open(this, kIOServiceSeize, 0))
			return false;
	}
	fCtx = (EvHalCtx *)IOMalloc(sizeof(EvHalCtx));
	if (!fCtx) {
		pci->close(this);
		return false;
	}
	memset(fCtx, 0, sizeof(*fCtx));
	fCtx->pci = pci;
	pci->retain();
	fCtx->lock = IORecursiveLockAlloc();
	ev_hal_init_ctx(fCtx);
	struct BarMap bars;
	memset(&bars, 0, sizeof(bars));
	if (ev_dev_on(fCtx, &bars, 0x1059) != 0) {
		pci->close(this);
		pci->release();
		IOFree(fCtx, sizeof(EvHalCtx));
		fCtx = NULL;
		return false;
	}
	IORecursiveLockLock(sCoreLock);
	IOPCIDevice *saved = ev_pci_push(pci);
	int32_t rc = virtio_snd_init_pci_inst(0, &fCtx->hal, &bars);
	if (rc == 0) {
		uint32_t streams = 0;
		uint8_t dir = 0;
		uint32_t feats = 0, chmin = 0, chmax = 0;
		uint64_t formats = 0, rates = 0;
		virtio_snd_counts_inst(0, NULL, &streams, NULL, NULL);
		for (uint32_t i = 0; i < streams && i < 8; i++) {
			dir = 0;
			if (virtio_snd_pcm_info_inst(0, i, &dir, &feats, &formats, &rates,
			    (uint8_t *)&chmin, (uint8_t *)&chmax) == 0 && dir == 0) {
				fStreamId = i;
				break;
			}
		}
		if (fStreamId == 0 && streams > 0 && dir != 0)
			rc = -1;
	}
	ev_pci_pop(saved);
	IORecursiveLockUnlock(sCoreLock);
	if (rc != 0) {
		ev_report("snd id=1059 init=%d -> IOAudioDevice FAIL\n", (int)rc);
		return false;
	}
	if (!super::start(provider))
		return false;
	fRunning = true;
	ev_report("snd id=1059 stream=%u -> virtio-snd registered as IOAudioDevice\n",
	    (unsigned)fStreamId);
	return true;
}

void EvAudioDevice::stop(IOService *provider)
{
	fRunning = false;
	super::stop(provider);
}

void EvAudioDevice::free()
{
	if (fCtx) {
		if (fCtx->pci) fCtx->pci->release();
		for (int i = 0; i < 6; i++)
			if (fCtx->maps[i]) fCtx->maps[i]->release();
		IOFree(fCtx, sizeof(EvHalCtx));
		fCtx = NULL;
	}
	super::free();
}

bool EvAudioDevice::initHardware(IOService *provider)
{
	(void)provider;
	setDeviceName("Easy Hypervisor virtio-snd");
	setDeviceShortName("virtio-snd");
	setManufacturerName("Easy Hypervisor");
	setDeviceModelName("evio-snd");
	setDeviceTransportType(kIOAudioDeviceTransportTypeVirtual);
	setDeviceCanBeDefault(kIOAudioDeviceCanBeDefaultOutput);

	EvAudioEngine *engine = new EvAudioEngine;
	if (!engine)
		return false;
	if (!engine->init(NULL)) {
		engine->release();
		return false;
	}
	const UInt32 frames = 4096;
	const UInt32 period = 1024;
	engine->fSampleFrames = frames;
	engine->fPeriodFrames = period;
	engine->fSampleBufBytes = frames * 4;
	engine->fSampleBuf = IOMalloc(engine->fSampleBufBytes);
	if (!engine->fSampleBuf) {
		engine->release();
		return false;
	}
	memset(engine->fSampleBuf, 0, engine->fSampleBufBytes);
	engine->fStreamId = fStreamId;

	fEngine = engine;
	IOReturn arc = activateAudioEngine(engine);
	if (arc != kIOReturnSuccess) {
		ev_report("snd: activateAudioEngine failed 0x%x\n", (unsigned)arc);
		engine->release();
		fEngine = NULL;
		return false;
	}
	return true;
}

#undef super
#define super IOService

bool Evcore::start(IOService *provider)
{
	if (!super::start(provider))
		return false;
	IOPCIDevice *pci = OSDynamicCast(IOPCIDevice, provider);
	if (!pci)
		return false;
	if (!pci->open(this)) {
		/* Some macOS versions auto-bind AppleVirtIO to 1af4:1044/1045/1052 in the
		 * default match category before evcore runs.  Seize the device from that
		 * owner so our own virtio driver can drive it. */
		if (!pci->open(this, kIOServiceSeize, 0)) {
			IOLog("evcore: failed to open IOPCIDevice\n");
			ev_com1_write("evcore: failed to open IOPCIDevice\r\n", 38);
			return false;
		}
	}
	(void)OSDynamicCast(IOService, pci);

	void *raw = IOMalloc(sizeof(EvHalCtx));
	EvHalCtx *c = (EvHalCtx *)raw;
	if (!c) {
		pci->close(this);
		return false;
	}
	memset(c, 0, sizeof(*c));
	c->pci = pci;
	pci->retain();

	struct HalTable *hal = &sEvHal;

	uint32_t id = (pci->configRead32(0) >> 16) & 0xffff;
	/* Only the evio-channel function (106a) owns the EVRP transport.  The
	 * evio-shmem function must not overwrite sSerialPci or start a second RPC
	 * poll thread: both would race on the single evio-channel device state. */
	c->lock = IORecursiveLockAlloc();
	sEvService = this;
	ev_hal_init_ctx(c);
	hal = &c->hal;
	if (id == 0x106a) {
		sSerialPci = pci;
		sEvCtx = c;
	}
	ev_com1_write("EVCORE_REPORT_BEGIN\r\n", 21);
	ev_report("start device id=%04x\n", (unsigned)id);
	IORecursiveLockLock(c->lock);
	ev_run_device(c, hal, (uint16_t)id);
	IORecursiveLockUnlock(c->lock);
#ifndef EVCORE_NO_RPC
	/*
	 * 106a can be start()ed concurrently more than once during early boot; only one
	 * instance may own the EVRP poll thread, otherwise two threads race on the static
	 * evio-channel RX/TX buffers and EVRP requests hang or get corrupted.
	 */
	if (id == 0x106a && sRpcStartLock) {
		IORecursiveLockLock(sRpcStartLock);
		if (sRpcActive && !sRpcThreadStarted) {
			thread_t th = nullptr;
			kern_return_t krc = kernel_thread_start(evcore_rpc_thread, c, &th);
			if (krc == KERN_SUCCESS) {
				sRpcThreadStarted = true;
				sEvCtx = c;
				thread_deallocate(th);
				ev_report("rpc server running\n");
			} else {
				sRpcActive = false;
			}
		}
		IORecursiveLockUnlock(sRpcStartLock);
	}
#endif
	ev_com1_write("EVCORE_REPORT_END\r\n", 19);

	if (!sRpcActive && !sBalKeep) {
		for (int i = 0; i < 6; i++) {
			if (c->maps[i])
				c->maps[i]->release();
		}
		pci->release();
		IOFree(c, sizeof(EvHalCtx));
		pci->close(this);
	}
	return true;
}

void Evcore::stop(IOService *provider)
{
	super::stop(provider);
}
