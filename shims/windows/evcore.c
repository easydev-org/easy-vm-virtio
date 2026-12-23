/*
 * Windows NT WDM driver shim (`evcore.sys`) for the portable Rust virtio core.
 *
 * Also builds for i686 (ReactOS 0.4.x) from the same source.  The glue is
 * intentionally small; all virtio protocol logic lives in crates/virtio-core
 * through the shared C ABI in shims/common/evcore_abi.h:
 *
 *   - PCI enumeration/config: HalGetBusDataByOffset(PCIConfiguration, ...) /
 *     HalSetBusDataByOffset(PCIConfiguration, ...)
 *   - BAR MMIO: MmMapIoSpace(MmNonCached) / MmUnmapIoSpace
 *   - DMA: MmAllocateContiguousMemory + MmGetPhysicalAddress (below 4 GiB)
 *   - time: KeQueryPerformanceCounter / KeStallExecutionProcessor
 *   - logging: DbgPrint and a report written to \SystemRoot\evcore-report.txt
 *
 * DriverEntry() scans every PCI bus/device/function for virtio modern
 * functions (1af4:1040..107f), runs the shared self-tests (blk, rng, balloon,
 * net, serial) and writes the report.  The report file lets a headless test
 * (WinPE startnet.cmd, ReactOS smoke) read the result without a debugger.
 */
#include <ntddk.h>
#include <stdarg.h>
#include <stdint.h>
#include <stddef.h>

#ifndef NULL
#define NULL ((void *)0)
#endif

/* Make sure size_t is the kernel's ULONG_PTR-sized type on both targets. */
typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;
typedef int32_t i32;

#include "evcore_abi.h"

#define EV_TAG 'EVCo'
#define EV_REPORT_PATH L"\\SystemRoot\\evcore-report.txt"
#define EV_REPORT_MAX 8192

static char sReport[EV_REPORT_MAX];
static size_t sReportLen;
static ULONG64 sPerfFreq;

/* Minimal kernel-safe formatter (no libc): %s %u %d %x %llx %llu %02x %% */
static int ev_vsnprintf(char *buf, size_t cap, const char *fmt, va_list ap)
{
	size_t o = 0;

#define PUT(ch) do { if (o + 1 < cap) buf[o] = (char)(ch); o++; } while (0)
	while (*fmt) {
		char c = *fmt++;
		if (c != '%') {
			PUT(c);
			continue;
		}
		int width = 0;
		int zero = 0;
		int lng = 0;
		int prec = -1;
		if (*fmt == '.') {
			fmt++;
			if (*fmt == '*') { prec = va_arg(ap, int); fmt++; }
			else {
				prec = 0;
				while (*fmt >= '0' && *fmt <= '9') { prec = prec * 10 + (*fmt - '0'); fmt++; }
			}
		}
		while (*fmt == '0' || (*fmt >= '1' && *fmt <= '9')) {
			if (*fmt == '0' && width == 0 && fmt[1] != '\0')
				zero = 1;
			else if (*fmt >= '1' && *fmt <= '9')
				width = width * 10 + (*fmt - '0');
			else
				width = width * 10;
			fmt++;
		}
		if (*fmt == 'l') { lng++; fmt++; }
		if (*fmt == 'l') { lng++; fmt++; }
		if (*fmt == '0' && width == 0) { zero = 1; fmt++; }
		c = *fmt++;
		char tmp[32];
		int n = 0;
		if (c == '%') {
			PUT('%');
		} else if (c == 's') {
			const char *s = va_arg(ap, const char *);
			int sn = 0;
			if (!s) s = "(null)";
			while (*s && (prec < 0 || sn < prec)) { PUT(*s++); sn++; }
		} else if (c == 'c') {
			PUT((char)va_arg(ap, int));
		} else if (c == 'u' || c == 'd' || c == 'x' || c == 'X') {
			unsigned long long v;
			int neg = 0;
			if (lng >= 2)
				v = va_arg(ap, unsigned long long);
			else if (lng == 1)
				v = va_arg(ap, unsigned long);
			else
				v = va_arg(ap, unsigned int);
			if (c == 'd' && (long long)v < 0) {
				neg = 1;
				v = (unsigned long long)(-(long long)v);
			}
			int base = (c == 'x' || c == 'X') ? 16 : 10;
			if (v == 0)
				tmp[n++] = '0';
			while (v) {
				int d = (int)(v % (unsigned)base);
				tmp[n++] = (char)(d < 10 ? '0' + d : (c == 'X' ? 'A' : 'a') + d - 10);
				v /= (unsigned)base;
			}
			int pad = width - n - neg;
			if (neg) PUT('-');
			for (int i = 0; i < pad; i++)
				PUT(zero ? '0' : ' ');
			while (n > 0)
				PUT(tmp[--n]);
		} else {
			PUT('%');
			PUT(c);
		}
	}
	if (cap > 0)
		buf[o < cap ? o : cap - 1] = '\0';
#undef PUT
	return (int)o;
}

extern void *memcpy(void *dst, const void *src, size_t n);
extern void *memset(void *dst, int c, size_t n);

/* ---- report buffer ---- */

static void ev_log(void *ctx, u8 level, const u8 *msg, size_t len)
{
	(void)ctx;
	char buf[256];
	size_t n = len < sizeof(buf) - 1 ? len : sizeof(buf) - 1;

	memcpy(buf, msg, n);
	buf[n] = '\0';
	(void)level;
	(void)buf;
}

static void ev_com1_write(const char *p, size_t n);

static void ev_report(const char *fmt, ...)
{
	va_list ap;
	char buf[512];
	int n;

	va_start(ap, fmt);
	n = ev_vsnprintf(buf, sizeof(buf), fmt, ap);
	va_end(ap);
	if (n < 0)
		return;
	if ((size_t)n >= sizeof(buf))
		n = (int)sizeof(buf) - 1;
	/* live line to COM1 so a hang part-way through is visible (no DbgPrint:
	 * ReactOS x64 KdPrint recursively re-enters KD on the same COM1) */
	if (sReportLen == 0)
		ev_com1_write("EVCORE_REPORT_BEGIN\r\n", 21);
	ev_com1_write(buf, (size_t)n);
	if (sReportLen + (size_t)n < sizeof(sReport)) {
		memcpy(sReport + sReportLen, buf, (size_t)n);
		sReportLen += (size_t)n;
		sReport[sReportLen] = '\0';
	}
}

/* Plain-text COM1 reporter (0x3F8), used by the ReactOS CD test where no
 * report file path is writable and the debug kernel owns the KD protocol.
 * Forward-declared above ev_report(). */
static void ev_com1_write(const char *p, size_t n)
{
	for (size_t i = 0; i < n; i++) {
		int guard = 100000;

		while ((__inbyte(0x3fd) & 0x20) == 0 && --guard > 0)
			;
		__outbyte(0x3f8, (u8)p[i]);
	}
}

static int ev_write_report(void)
{
	UNICODE_STRING path;
	OBJECT_ATTRIBUTES oa;
	IO_STATUS_BLOCK iosb;
	HANDLE h = NULL;
	NTSTATUS st;
	LARGE_INTEGER off;

	RtlInitUnicodeString(&path, EV_REPORT_PATH);
	InitializeObjectAttributes(&oa, &path, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE,
		NULL, NULL);
	st = ZwCreateFile(&h, FILE_WRITE_DATA | SYNCHRONIZE, &oa, &iosb, NULL,
		FILE_ATTRIBUTE_NORMAL, FILE_SHARE_READ | FILE_SHARE_WRITE,
		FILE_OVERWRITE_IF, FILE_SYNCHRONOUS_IO_NONALERT | FILE_NON_DIRECTORY_FILE,
		NULL, 0);
	if (!NT_SUCCESS(st)) {
		/* ReactOS boot-start drivers run before \SystemRoot is available:
		 * try \??\X:\evcore-report.txt for the first few drive letters. */
		static const WCHAR letters[] = { 'C', 'D', 'E', 'F', 'G', 'H' };
		for (unsigned i = 0; i < sizeof(letters) / sizeof(letters[0]); i++) {
			WCHAR name[] = L"\\??\\C:\\evcore-report.txt";
			name[4] = letters[i];
			RtlInitUnicodeString(&path, name);
			InitializeObjectAttributes(&oa, &path,
				OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, NULL);
			st = ZwCreateFile(&h, FILE_WRITE_DATA | SYNCHRONIZE, &oa, &iosb, NULL,
				FILE_ATTRIBUTE_NORMAL, FILE_SHARE_READ | FILE_SHARE_WRITE,
				FILE_OVERWRITE_IF, FILE_SYNCHRONOUS_IO_NONALERT | FILE_NON_DIRECTORY_FILE,
				NULL, 0);
			if (NT_SUCCESS(st))
				break;
		}
	}
	if (!NT_SUCCESS(st)) {
		;
		return 0;
	}
	off.QuadPart = 0;
	st = ZwWriteFile(h, NULL, NULL, NULL, &iosb, sReport, (ULONG)sReportLen, &off, NULL);
	if (!NT_SUCCESS(st))
		;
	ZwClose(h);
	return NT_SUCCESS(st);
}

/* ---- HalTable glue ---- */

struct HalCtx {
	ULONG bus;
	ULONG slot;      /* PCI_SLOT_NUMBER as ULONG */
	void *bars[6];   /* mapped BAR virtual addresses */
	ULONG bar_sizes[6];
	int nbars;
};

static u8 h_mmio_read8(void *ctx, size_t a) { (void)ctx; return *(volatile u8 *)a; }
static void h_mmio_write8(void *ctx, size_t a, u8 v) { (void)ctx; *(volatile u8 *)a = v; }
static u16 h_mmio_read16(void *ctx, size_t a) { (void)ctx; return *(volatile u16 *)a; }
static void h_mmio_write16(void *ctx, size_t a, u16 v) { (void)ctx; *(volatile u16 *)a = v; }
static u32 h_mmio_read32(void *ctx, size_t a) { (void)ctx; return *(volatile u32 *)a; }
static void h_mmio_write32(void *ctx, size_t a, u32 v) { (void)ctx; *(volatile u32 *)a = v; }

/* x86 legacy PCI config mechanism #1 (CF8h/CFCh), used as a fallback when the
 * HAL has no PCIConfiguration bus handler yet (ReactOS boot-start drivers run
 * before the PCI bus driver registers one). */
static u32 pci_cf8(struct HalCtx *c, ULONG offset)
{
	u32 dev = (c->slot >> 0) & 0x1f;
	u32 fn = (c->slot >> 5) & 0x7;
	return 0x80000000u | (c->bus << 16) | (dev << 11) | (fn << 8) | (offset & 0xfcu);
}

static ULONG pci_cf_read(struct HalCtx *c, ULONG offset, ULONG len, void *buf)
{
	u8 *out = (u8 *)buf;
	ULONG done = 0;

	if (offset + len > 256)
		return 0;
	while (done < len) {
		ULONG at = (offset + done) & ~3u;
		u32 v;

		__outdword(0xcf8, pci_cf8(c, at));
		v = __indword(0xcfc);
		for (ULONG i = (offset + done) - at; i < 4 && done < len; i++)
			out[done++] = (u8)(v >> (i * 8));
	}
	return done;
}

static ULONG pci_cf_write(struct HalCtx *c, ULONG offset, ULONG len, const void *buf)
{
	const u8 *in = (const u8 *)buf;
	ULONG done = 0;

	if (offset + len > 256)
		return 0;
	while (done < len) {
		ULONG at = (offset + done) & ~3u;
		ULONG start = (offset + done) - at;
		u32 v = 0;

		__outdword(0xcf8, pci_cf8(c, at));
		if (start != 0 || len - done < 4)
			v = __indword(0xcfc);
		for (ULONG i = start; i < 4 && done < len; i++)
			v = (v & ~(0xffu << (i * 8))) | ((u32)in[done++] << (i * 8));
		__outdword(0xcf8, pci_cf8(c, at));
		__outdword(0xcfc, v);
	}
	return done;
}

static ULONG pci_read_bytes(struct HalCtx *c, ULONG offset, ULONG len, void *buf)
{
	ULONG n = HalGetBusDataByOffset(PCIConfiguration, c->bus, c->slot, buf, offset, len);
	if (n >= len)
		return n;
	return pci_cf_read(c, offset, len, buf);
}

static ULONG pci_write_bytes(struct HalCtx *c, ULONG offset, ULONG len, const void *buf)
{
	ULONG n = HalSetBusDataByOffset(PCIConfiguration, c->bus, c->slot, (PVOID)buf, offset, len);
	if (n >= len)
		return n;
	return pci_cf_write(c, offset, len, buf);
}

static u32 h_pci_read_config(void *ctx, u16 off, u8 len)
{
	struct HalCtx *c = ctx;
	u32 val = 0;

	if (len > 4)
		len = 4;
	pci_read_bytes(c, off, len, &val);
	return val;
}

static void h_pci_write_config(void *ctx, u16 off, u8 len, u32 val)
{
	struct HalCtx *c = ctx;

	if (len > 4)
		len = 4;
	pci_write_bytes(c, off, len, &val);
}

static int h_dma_alloc(void *ctx, size_t len, size_t align, struct DmaBuf *out)
{
	(void)ctx;
	(void)align;
	PHYSICAL_ADDRESS highest;
	size_t size = (len + PAGE_SIZE - 1) & ~(size_t)(PAGE_SIZE - 1);
	void *virt;
	PHYSICAL_ADDRESS pa;

	highest.QuadPart = 0xFFFFFFFFULL; /* stay below 4 GiB for any guest */
	virt = MmAllocateContiguousMemory(size, highest);
	if (virt == NULL)
		return 0;
	memset(virt, 0, size);
	pa = MmGetPhysicalAddress(virt);
	if (pa.QuadPart == 0) {
		MmFreeContiguousMemory(virt);
		return 0;
	}
	out->virt = (u8 *)virt;
	out->dma = (u64)pa.QuadPart;
	out->len = size;
	return 1;
}

static void h_dma_free(void *ctx, const struct DmaBuf *b)
{
	(void)ctx;
	if (b->virt)
		MmFreeContiguousMemory(b->virt);
}

static void h_dma_sync_for_device(void *ctx, const struct DmaBuf *b) { (void)ctx; (void)b; }
static void h_dma_sync_for_cpu(void *ctx, const struct DmaBuf *b) { (void)ctx; (void)b; }

static u64 h_now_us(void *ctx)
{
	LARGE_INTEGER cnt;
	u64 c, f, sec, rem;

	(void)ctx;
	if (sPerfFreq == 0) {
		LARGE_INTEGER freq;
		KeQueryPerformanceCounter(&freq);
		sPerfFreq = (ULONG64)freq.QuadPart;
		if (sPerfFreq == 0)
			sPerfFreq = 10000000ULL;
	}
	cnt = KeQueryPerformanceCounter(NULL);
	c = (u64)cnt.QuadPart;
	f = sPerfFreq;
	sec = c / f;
	rem = c % f;
	return sec * 1000000ULL + (rem * 1000000ULL) / f;
}

static void h_delay_us(void *ctx, u32 us)
{
	(void)ctx;
	KeStallExecutionProcessor(us);
}

static size_t h_page_size(void *ctx)
{
	(void)ctx;
	return PAGE_SIZE;
}

static struct HalTable sHal;

static void map_bars(struct HalCtx *c, struct BarMap *bars)
{
	memset(bars, 0, sizeof(*bars));
	for (int i = 0; i < 6; i++) {
		u32 bar = 0, bar_hi = 0;
		u64 addr, size, mask;
		u8 type;
		int is64;

		pci_read_bytes(c, 0x10 + i * 4, 4, &bar);
		if ((bar & 1) != 0)
			continue; /* I/O BAR */
		type = (u8)((bar >> 1) & 3);
		if (type == 1)
			continue; /* reserved */
		is64 = (type == 2);
		addr = (u64)(bar & ~0xfu);
		if (is64 && i < 5) {
			pci_read_bytes(c, 0x10 + (i + 1) * 4, 4, &bar_hi);
			addr |= ((u64)bar_hi << 32);
		}
		/* virtio-modern BARs are small and fixed: BAR0 (common cfg) and the
		 * 64-bit BAR4 (notify/ISR/device cfg) are up to 16 KiB, the other
		 * 32-bit BARs 4 KiB.  Avoid config writes (BAR-size probing) so the
		 * driver also works on PnP systems that own PCI config space. */
		if (i == 0 || i == 4)
			size = 0x4000;
		else
			size = 0x1000;
		if (addr == 0 && size != 0) {
			/* Unassigned BAR (PCI hotplug / PnP not run yet): place it in a
			 * private high-MMIO window, one slot per (device,function,BAR). */
			u64 base = 0xfd000000ULL + ((u64)c->slot + 1) * 0x10000ULL
				+ (u64)i * 0x4000ULL;
			u32 lo = (u32)(base & 0xffffffffu) | (bar & 0xfu);

			pci_write_bytes(c, 0x10 + i * 4, 4, &lo);
			if (is64 && i < 5) {
				u32 hi = (u32)(base >> 32);
				pci_write_bytes(c, 0x10 + (i + 1) * 4, 4, &hi);
			}
			{
				u16 cmd = (u16)h_pci_read_config(c, 0x04, 2);
				cmd |= 0x2; /* memory space */
				h_pci_write_config(c, 0x04, 2, cmd);
			}
			addr = base;
			ev_report("assigned BAR%u addr=0x%llx\n", (unsigned)i,
				(unsigned long long)addr);
		}
		if (addr == 0 || size == 0 || size > 0x10000000ULL)
			continue;
		{
			PHYSICAL_ADDRESS pa;
			void *virt;

			pa.QuadPart = (LONGLONG)addr;
			virt = MmMapIoSpace(pa, (SIZE_T)size, MmNonCached);
			if (virt == NULL) {
				ev_report("bar%u map failed addr=0x%llx size=0x%llx\n",
					(unsigned)i, (unsigned long long)addr,
					(unsigned long long)size);
				continue;
			}
			c->bars[i] = virt;
			c->bar_sizes[i] = (ULONG)size;
			c->nbars++;
			bars->bases[i] = (size_t)virt;
			if (is64 && i < 5) {
				/* both halves of the 64-bit BAR alias the same mapping;
				 * only slot i owns it (unmap_bars releases each slot once) */
				bars->bases[i + 1] = (size_t)virt;
				i++;
			}
		}
	}
}

static void unmap_bars(struct HalCtx *c)
{
	for (int i = 0; i < 6; i++) {
		if (c->bars[i]) {
			PHYSICAL_ADDRESS pa;
			pa.QuadPart = 0;
			(void)pa;
			MmUnmapIoSpace(c->bars[i], c->bar_sizes[i]);
			c->bars[i] = NULL;
		}
	}
}

static void run_device(struct HalCtx *c, u16 did)
{
	struct BarMap bars;
	u32 type = (u32)(did - 0x1040);

	memset(&bars, 0, sizeof(bars));
	map_bars(c, &bars);
	if (bars.bases[4] == 0) {
		u32 cfgb[6];
		for (int j = 0; j < 6; j++)
			pci_read_bytes(c, (ULONG)(0x10 + j * 4), 4, &cfgb[j]);
		ev_report("id=%04x: no BAR mapped cfg=%x %x %x %x %x %x cmd=%x\n",
			(unsigned)did, (unsigned)cfgb[0], (unsigned)cfgb[1], (unsigned)cfgb[2],
			(unsigned)cfgb[3], (unsigned)cfgb[4], (unsigned)cfgb[5],
			(unsigned)h_pci_read_config(c, 0x04, 2));
		unmap_bars(c);
		return;
	}
	if (type == 1) {
		struct EvNetTest r;
		ev_net_selftest(&sHal, &bars, &r);
		ev_report("net id=%04x feats=0x%llx mac=%02x:%02x:%02x:%02x:%02x:%02x link=%d tx=%d rx=%d -> NET_TEST %s\n",
			(unsigned)did, (unsigned long long)r.feats, r.mac[0], r.mac[1],
			r.mac[2], r.mac[3], r.mac[4], r.mac[5], (int)r.link_up,
			(int)r.tx_rc, (int)r.rx_rc, r.pass ? "PASS" : "FAIL");
	} else if (type == 2) {
		struct EvBlkTest r;
		ev_blk_selftest(&sHal, &bars, "BLK-WRITE-TEST-WINDOWS-OS!", &r);
		ev_report("blk id=%04x init=%d cap=%llu blksize=%u feats=0x%llx read0=%d write=%d flush=%d readback=%d data=%s -> BLK_TEST %s\n",
			(unsigned)did, (int)r.init_rc, (unsigned long long)r.cap, (unsigned)r.blksize,
			(unsigned long long)r.feats, (int)r.rn, (int)r.wn, (int)r.fl,
			(int)r.rn2, r.data, r.pass ? "PASS" : "FAIL");
	} else if (type == 3) {
		i32 rc = virtio_serial_init_pci(&sHal, &bars);
		i32 port = -1;
		if (rc == 0) {
			for (int i = 0; i < 2000; i++) {
				virtio_serial_poll();
				port = virtio_serial_port();
				if (port > 0)
					break;
				h_delay_us(c, 1000);
			}
			virtio_serial_shutdown();
		}
		ev_report("serial id=%04x init=%d port=%d -> SERIAL_TEST %s\n",
			(unsigned)did, (int)rc, (int)port,
			(rc == 0 && port > 0) ? "PASS" : "FAIL");
	} else if (type == 4) {
		struct EvRngTest r;
		ev_rng_selftest(&sHal, &bars, &r);
		ev_report("rng id=%04x feats=0x%llx n1=%d n2=%d data=%02x%02x%02x%02x -> RNG_TEST %s\n",
			(unsigned)did, (unsigned long long)r.feats, (int)r.n1, (int)r.n2,
			r.data[0], r.data[1], r.data[2], r.data[3],
			r.pass ? "PASS" : "FAIL");
	} else if (type == 5) {
		struct EvBalloonTest r;
		ev_balloon_selftest(&sHal, &bars, &r);
		ev_report("balloon id=%04x feats=0x%llx num=%u inf=%d actual_inf=%u def=%d actual_def=%u -> BALLOON_TEST %s\n",
			(unsigned)did, (unsigned long long)r.feats, (unsigned)r.num_pages,
			(int)r.inf_rc, (unsigned)r.actual_after_inf, (int)r.def_rc,
			(unsigned)r.actual_after_def, r.pass ? "PASS" : "FAIL");
	} else if (type == 18) {
		struct EvInputTest r;
		ev_input_selftest(&sHal, &bars, &r);
		ev_report("input id=%04x name=\"%s\" has_key=%d feats=0x%llx -> INPUT_TEST %s\n",
			(unsigned)did, r.name, r.has_key, (unsigned long long)r.feats,
			r.pass ? "PASS" : "FAIL");
	} else if (type == 9) {
		struct EvP9Test r;
		ev_p9_selftest(&sHal, &bars, &r);
		ev_report("p9 id=%04x tag=%s ver=%d attach=%d read=%d data=%.31s -> P9_TEST %s\n",
			(unsigned)did, r.tag, (int)r.ver_rc, (int)r.attach_rc, (int)r.read_rc,
			r.data, r.pass ? "PASS" : "FAIL");
	} else if (type == 8) {
		struct EvScsiTest r;
		ev_scsi_selftest(&sHal, &bars, "SCSI-WRITE-TEST-WINDOWS", &r);
		ev_report("scsi id=%04x tur=%d inq=%d cap=%d lba=%u bs=%u wr=%d rd=%d data=%.24s -> SCSI_TEST %s\n",
			(unsigned)did, (int)r.tur_rc, (int)r.inq_rc, (int)r.cap_rc,
			(unsigned)r.last_lba, (unsigned)r.block_len, (int)r.write_rc,
			(int)r.read_rc, r.data, r.pass ? "PASS" : "FAIL");
	} else if (type == 16) {
		struct EvGpuTest r;
		ev_gpu_selftest(&sHal, &bars, &r);
		ev_report("gpu id=%04x disp=%ux%u fb=%ux%u flush=%d -> GPU_TEST %s\n",
			(unsigned)did, (unsigned)r.disp_w, (unsigned)r.disp_h,
			(unsigned)r.width, (unsigned)r.height, (int)r.flush_rc,
			r.pass ? "PASS" : "FAIL");
	} else if (type == 25) {
		struct EvSndTest r;
		ev_snd_selftest(&sHal, &bars, &r);
		ev_report("snd id=%04x streams=%u dir=%u setup=%d play=%d -> SND_TEST %s\n",
			(unsigned)did, (unsigned)r.streams, (unsigned)r.direction,
			(int)r.setup_rc, (int)r.play_rc, r.pass ? "PASS" : "FAIL");
	} else if (type == 19) {
		struct EvVsockTest r;
		ev_vsock_selftest(&sHal, &bars, &r);
		ev_report("vsock id=%04x cid=%llu state=%d send=%d recv=%d data=%.32s -> VSOCK_TEST %s\n",
			(unsigned)did, (unsigned long long)r.guest_cid, (int)r.state,
			(int)r.send_rc, (int)r.recv_rc, r.data, r.pass ? "PASS" : "FAIL");
	}
	unmap_bars(c);
}

static void run_all(void)
{
	struct HalCtx c;
	int found = 0;

	sReportLen = 0;
	sReport[0] = '\0';
	memset(&sHal, 0, sizeof(sHal));
	sHal.ctx = &c;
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
	sHal.log = ev_log;

	ev_report("evcore windows/nt WDM shim starting\n");
	for (ULONG bus = 0; bus < 16; bus++) {
		for (ULONG dev = 0; dev < 32; dev++) {
			for (ULONG fn = 0; fn < 8; fn++) {
				PCI_SLOT_NUMBER slot;
				u32 id = 0;
				u16 ven, did;

				slot.u.AsULONG = 0;
				slot.u.bits.DeviceNumber = dev;
				slot.u.bits.FunctionNumber = fn;
				memset(&c, 0, sizeof(c));
				c.bus = bus;
				c.slot = slot.u.AsULONG;
				if (pci_read_bytes(&c, 0, 4, &id) < 4)
					continue;
				ven = (u16)(id & 0xffff);
				did = (u16)(id >> 16);
				if (ven != 0x1af4 || did < 0x1040 || did > 0x107f) {
					if (fn == 0)
						break; /* no multi-function device */
					continue;
				}
				found++;
				ev_report("device bus=%u dev=%u fn=%u id=%04x:%04x\n",
					(unsigned)bus, (unsigned)dev, (unsigned)fn,
					(unsigned)ven, (unsigned)did);
				run_device(&c, did);
			}
		}
	}
	if (found == 0)
		ev_report("no virtio PCI devices found\n");
}

static VOID NTAPI ev_unload(PDRIVER_OBJECT drv)
{
	(void)drv;
}

static BOOLEAN ev_bar_ready(void)
{
	struct HalCtx c;
	for (ULONG bus = 0; bus < 4; bus++) {
		for (ULONG dev = 0; dev < 32; dev++) {
			PCI_SLOT_NUMBER slot;
			u32 id = 0, bar4 = 0;
			u16 ven, did;

			slot.u.AsULONG = 0;
			slot.u.bits.DeviceNumber = dev;
			memset(&c, 0, sizeof(c));
			c.bus = bus;
			c.slot = slot.u.AsULONG;
			if (pci_read_bytes(&c, 0, 4, &id) < 4)
				continue;
			ven = (u16)(id & 0xffff);
			did = (u16)(id >> 16);
			if (ven != 0x1af4 || did < 0x1040 || did > 0x107f)
				continue;
			h_pci_read_config(&c, 0x20, 4);
			pci_read_bytes(&c, 0x20, 4, &bar4);
			if (bar4 != 0)
				return TRUE;
		}
	}
	return FALSE;
}

/* ReactOS (and any PnP OS) assigns PCI BARs to devices added after the
 * firmware ran, asynchronously after boot-start drivers run.  Wait for the
 * BARs, then run the shared self-tests once. */
static VOID NTAPI ev_bar_thread(PVOID ctx)
{
	(void)ctx;
	for (int i = 0; i < 300; i++) {
		LARGE_INTEGER due;
		if (ev_bar_ready())
			break;
		due.QuadPart = -2000000LL; /* 200 ms relative */
		KeDelayExecutionThread(KernelMode, FALSE, &due);
	}
	run_all();
	(void)ev_write_report();
	ev_com1_write("EVCORE_REPORT_END\r\n", 19);
}

NTSTATUS DriverEntry(PDRIVER_OBJECT DriverObject, PUNICODE_STRING RegistryPath)
{
	HANDLE th = NULL;
	NTSTATUS st;

	(void)RegistryPath;
	DriverObject->DriverUnload = ev_unload;
	if (ev_bar_ready()) {
		run_all();
		(void)ev_write_report();
		ev_com1_write("EVCORE_REPORT_END\r\n", 19);
		return STATUS_SUCCESS;
	}
	st = PsCreateSystemThread(&th, THREAD_ALL_ACCESS, NULL, NULL, NULL,
		ev_bar_thread, NULL);
	if (NT_SUCCESS(st))
		ZwClose(th);
	else
		ev_report("cannot start BAR-wait thread: 0x%08x\n", (unsigned)st);
	return STATUS_SUCCESS;
}
