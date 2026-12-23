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
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/pci/IOPCIDevice.h>
#include <kern/clock.h>
#include <mach/kmod.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "evcore.h"

extern "C" {
#include "evcore_abi.h"
}

static IOLock *ev_report_lock;

#define super IOService
OSDefineMetaClassAndStructors(Evcore, IOService)

/* Allocate the report lock before any Evcore instance can start. */
__attribute__((constructor)) static void evcore_ctor(void)
{
	ev_report_lock = IOLockAlloc();
}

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
	EvDmaAlloc dma[64];
	int ndma;
};

static uint8_t ev_mmio8(void *c, size_t a) { (void)c; return *(volatile uint8_t *)a; }
static void ev_mmio_w8(void *c, size_t a, uint8_t v) { (void)c; *(volatile uint8_t *)a = v; }
static uint16_t ev_mmio16(void *c, size_t a) { (void)c; return *(volatile uint16_t *)a; }
static void ev_mmio_w16(void *c, size_t a, uint16_t v) { (void)c; *(volatile uint16_t *)a = v; }
static uint32_t ev_mmio32(void *c, size_t a) { (void)c; return *(volatile uint32_t *)a; }
static void ev_mmio_w32(void *c, size_t a, uint32_t v) { (void)c; *(volatile uint32_t *)a = v; }

static uint32_t ev_pci_r(void *cookie, uint16_t off, uint8_t len)
{
	EvHalCtx *c = (EvHalCtx *)cookie;
	IOPCIDevice *pci = c->pci;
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
	EvHalCtx *c = (EvHalCtx *)cookie;
	IOPCIDevice *pci = c->pci;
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
	EvHalCtx *c = (EvHalCtx *)cookie;
	(void)align;
	if (c->ndma >= 64)
		return 0;
	size_t size = (len + PAGE_SIZE - 1) & ~(size_t)(PAGE_SIZE - 1);
	IOBufferMemoryDescriptor *desc = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
		kernel_task, kIODirectionInOut | kIOMemoryPhysicallyContiguous,
		( mach_vm_size_t)size, 0xFFFFFFFFULL);
	if (!desc)
		return 0;
	IOPhysicalAddress phys = desc->getPhysicalAddress();
	void *virt = desc->getBytesNoCopy();
	if (!virt || !phys) {
		desc->release();
		return 0;
	}
	memset(virt, 0, size);
	EvDmaAlloc *a = &c->dma[c->ndma++];
	a->desc = desc;
	a->virt = virt;
	a->phys = phys;
	a->len = size;
	out->virt = (uint8_t *)virt;
	out->dma = (uint64_t)phys;
	out->len = size;
	return 1;
}

static void ev_dma_free(void *cookie, const struct DmaBuf *buf)
{
	EvHalCtx *c = (EvHalCtx *)cookie;
	for (int i = 0; i < c->ndma; i++) {
		EvDmaAlloc *a = &c->dma[i];
		if (a->virt == buf->virt) {
			/* clear the slot; descriptors are short-lived */
			EvDmaAlloc tmp = *a;
			for (int j = i; j + 1 < c->ndma; j++)
				c->dma[j] = c->dma[j + 1];
			c->ndma--;
			if (tmp.desc)
				tmp.desc->release();
			return;
		}
	}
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
		struct EvNetTest r;
		ev_net_selftest(hal, &bars, &r);
		ev_report("net id=%04x feats=0x%llx mac=%02x:%02x:%02x:%02x:%02x:%02x link=%d tx=%d rx=%d -> NET_TEST %s\n",
			did, (unsigned long long)r.feats, r.mac[0], r.mac[1], r.mac[2],
			r.mac[3], r.mac[4], r.mac[5], r.link_up, r.tx_rc, r.rx_rc,
			r.pass ? "PASS" : "FAIL");
	} else if (type == 2) {
		/* The shared blk selftest writes sector 8.  Only run it on a small
		 * scratch disk; never write to the OpenCore ESP or the macOS system
		 * disk that macOS itself may have bound to this PCI function. */
		if (virtio_blk_init_pci(hal, &bars) == 0) {
			uint64_t cap = virtio_blk_capacity();
			uint32_t bsz = virtio_blk_block_size();
			virtio_blk_shutdown();
			if (cap * (uint64_t)bsz <= 16ULL * 1024 * 1024) {
				struct EvBlkTest r;
				ev_blk_selftest(hal, &bars, "BLK-WRITE-TEST-DARWIN!", &r);
				ev_report("blk id=%04x cap=%llu blksize=%u feats=0x%llx read0=%d write=%d flush=%d readback=%d data=%s -> BLK_TEST %s\n",
					did, (unsigned long long)r.cap, r.blksize, (unsigned long long)r.feats,
					r.rn, r.wn, r.fl, r.rn2, r.data, r.pass ? "PASS" : "FAIL");
			} else {
				ev_report("blk id=%04x cap=%llu blksize=%u -> BLK_TEST SKIP (not a scratch disk)\n",
					did, (unsigned long long)cap, bsz);
			}
		} else {
			ev_report("blk id=%04x init failed -> BLK_TEST FAIL\n", did);
		}
	} else if (type == 3) {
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
			virtio_serial_shutdown();
		}
		ev_report("serial id=%04x init=%d port=%d -> SERIAL_TEST %s\n", did,
			(int)rc, (int)port, (rc == 0 && port > 0) ? "PASS" : "FAIL");
	} else if (type == 4) {
		struct EvRngTest r;
		ev_rng_selftest(hal, &bars, &r);
		ev_report("rng id=%04x feats=0x%llx n1=%d n2=%d data=%02x%02x%02x%02x -> RNG_TEST %s\n",
			did, (unsigned long long)r.feats, r.n1, r.n2, r.data[0], r.data[1],
			r.data[2], r.data[3], r.pass ? "PASS" : "FAIL");
	} else if (type == 5) {
		struct EvBalloonTest r;
		ev_balloon_selftest(hal, &bars, &r);
		ev_report("balloon id=%04x feats=0x%llx num=%u inf=%d actual_inf=%u def=%d actual_def=%u -> BALLOON_TEST %s\n",
			did, (unsigned long long)r.feats, r.num_pages, r.inf_rc,
			r.actual_after_inf, r.def_rc, r.actual_after_def,
			r.pass ? "PASS" : "FAIL");
	} else if (type == 18) {
		struct EvInputTest r;
		ev_input_selftest(hal, &bars, &r);
		ev_report("input id=%04x name=\"%s\" has_key=%d feats=0x%llx -> INPUT_TEST %s\n",
			did, r.name, r.has_key, (unsigned long long)r.feats,
			r.pass ? "PASS" : "FAIL");
	} else if (type == 9) {
		struct EvP9Test r;
		ev_p9_selftest(hal, &bars, &r);
		ev_report("p9 id=%04x tag=%s ver=%d attach=%d read=%d data=%.31s -> P9_TEST %s\n",
			did, r.tag, r.ver_rc, r.attach_rc, r.read_rc, r.data,
			r.pass ? "PASS" : "FAIL");
	} else if (type == 8) {
		struct EvScsiTest r;
		ev_scsi_selftest(hal, &bars, "SCSI-WRITE-TEST-DARWIN", &r);
		ev_report("scsi id=%04x tur=%d inq=%d cap=%d lba=%u bs=%u wr=%d rd=%d data=%.24s -> SCSI_TEST %s\n",
			did, r.tur_rc, r.inq_rc, r.cap_rc, r.last_lba, r.block_len,
			r.write_rc, r.read_rc, r.data, r.pass ? "PASS" : "FAIL");
	} else if (type == 16) {
		struct EvGpuTest r;
		ev_gpu_selftest(hal, &bars, &r);
		ev_report("gpu id=%04x disp=%ux%u fb=%ux%u flush=%d -> GPU_TEST %s\n",
			did, r.disp_w, r.disp_h, r.width, r.height, r.flush_rc,
			r.pass ? "PASS" : "FAIL");
	} else if (type == 25) {
		struct EvSndTest r;
		ev_snd_selftest(hal, &bars, &r);
		ev_report("snd id=%04x streams=%u dir=%u setup=%d play=%d -> SND_TEST %s\n",
			did, r.streams, r.direction, r.setup_rc, r.play_rc,
			r.pass ? "PASS" : "FAIL");
	} else if (type == 19) {
		struct EvVsockTest r;
		ev_vsock_selftest(hal, &bars, &r);
		ev_report("vsock id=%04x cid=%llu state=%d send=%d recv=%d data=%.32s -> VSOCK_TEST %s\n",
			did, (unsigned long long)r.guest_cid, r.state, r.send_rc, r.recv_rc,
			r.data, r.pass ? "PASS" : "FAIL");
	}
}

bool Evcore::start(IOService *provider)
{
	if (!super::start(provider))
		return false;
	IOPCIDevice *pci = OSDynamicCast(IOPCIDevice, provider);
	if (!pci)
		return false;
	if (!pci->open(this)) {
		IOLog("evcore: failed to open IOPCIDevice\n");
		return false;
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

	struct HalTable hal;
	memset(&hal, 0, sizeof(hal));
	hal.ctx = c;
	hal.mmio_read8 = ev_mmio8;
	hal.mmio_write8 = ev_mmio_w8;
	hal.mmio_read16 = ev_mmio16;
	hal.mmio_write16 = ev_mmio_w16;
	hal.mmio_read32 = ev_mmio32;
	hal.mmio_write32 = ev_mmio_w32;
	hal.pci_read_config = ev_pci_r;
	hal.pci_write_config = ev_pci_w;
	hal.dma_alloc = ev_dma_alloc;
	hal.dma_free = ev_dma_free;
	hal.dma_sync_for_device = ev_dma_sync;
	hal.dma_sync_for_cpu = ev_dma_sync;
	hal.now_us = ev_now_us;
	hal.delay_us = ev_delay_us;
	hal.page_size = ev_page_size;
	hal.log = ev_log;

	uint32_t id = (pci->configRead32(0) >> 16) & 0xffff;
	ev_com1_write("EVCORE_REPORT_BEGIN\r\n", 21);
	ev_report("start device id=%04x\n", (unsigned)id);
	ev_run_device(c, &hal, (uint16_t)id);
	ev_com1_write("EVCORE_REPORT_END\r\n", 19);

	for (int i = 0; i < 6; i++) {
		if (c->maps[i])
			c->maps[i]->release();
	}
	while (c->ndma > 0)
		c->dma[--c->ndma].desc->release();
	pci->release();
	IOFree(c, sizeof(EvHalCtx));
	pci->close(this);
	return true;
}

void Evcore::stop(IOService *provider)
{
	super::stop(provider);
}
