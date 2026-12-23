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
#include <stdbool.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "evcore_abi.h"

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
			virtio_serial_shutdown();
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
