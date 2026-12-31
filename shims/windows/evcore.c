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
#include <ntifs.h>
#include <ntimage.h>
#include <stdarg.h>
#include <stdint.h>
#include <stddef.h>
#ifndef BYTE
#define BYTE unsigned char
#endif
#ifndef SEC_IMAGE
#define SEC_IMAGE 0x1000000
#endif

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
#include "evcore_exec_abi.h"

static void ev_diag(const char *msg);
#define EV_TAG 'EVCo'
#define EV_REPORT_PATH L"\\SystemRoot\\evcore-report.txt"
#define EV_REPORT_MAX 8192

static char sReport[EV_REPORT_MAX];
static size_t sReportLen;
static ULONG64 sPerfFreq;

/* Minimal kernel-safe formatter (no libc): %s %u %d %x %llx %llu %02x %% */
static int ev_vwfmt(char *buf, size_t cap, const char *fmt, va_list ap)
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

static void ev_com1_write(const char *p, size_t n);

static void ev_log(void *ctx, u8 level, const u8 *msg, size_t len)
{
	(void)ctx;
	(void)level;
	char buf[256];
	size_t n = len < sizeof(buf) - 2 ? len : sizeof(buf) - 2;

	memcpy(buf, msg, n);
	buf[n++] = '\n';
	buf[n] = '\0';
	/* Emit through COM1 directly (the HAL log is used for EVBENCH lines and other
	 * driver diagnostics before/around the EVCORE_REPORT section). */
	ev_com1_write(buf, n);
}

static void ev_report(const char *fmt, ...)
{
	va_list ap;
	char buf[512];
	int n;

	va_start(ap, fmt);
	n = ev_vwfmt(buf, sizeof(buf), fmt, ap);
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
static struct HalCtx sEvHalCtx;
static struct BarMap sEvBars;
static struct HalTable sEvHal;
static int sEvKeepBars;

/* ---- native virtio-rng: feed virtio-rng entropy into the CNG pool ---- */
typedef NTSTATUS (*EvEntropyRegisterSourceFn)(PVOID *, ULONG, PCWSTR);
typedef NTSTATUS (*EvEntropyProvideDataFn)(PVOID, PVOID, ULONG, ULONG);

static PVOID sRngCngHandle;
static struct HalCtx sRngCtx;
static struct BarMap sRngBars;
static struct HalTable sRngHal;
static EvEntropyProvideDataFn sRngProvide;
static int sRngFeedCount;

static VOID NTAPI
ev_rng_thread(PVOID ctx)
{
	(void)ctx;
	for (;;) {
		u8 buf[64];
		int n;
		LARGE_INTEGER due;

		n = virtio_rng_read_inst(0, buf, sizeof(buf));
		if (n > 0 && sRngProvide != NULL && sRngCngHandle != NULL) {
			/* 8 bits of entropy per byte (max accepted is 8000 per byte). */
			NTSTATUS st = sRngProvide(sRngCngHandle, buf, (ULONG)n, (ULONG)n * 8);
			if (!NT_SUCCESS(st))
				ev_report("virtio-rng EntropyProvideData failed 0x%08x\n", (unsigned)st);
			else if (sRngFeedCount++ == 0)
				ev_report("virtio-rng fed %d bytes into CNG entropy pool\n", n);
		}
		due.QuadPart = -1000000LL; /* 100 ms */
		KeDelayExecutionThread(KernelMode, FALSE, &due);
	}
}

/* ---- native virtio-balloon ---- */
#define EVBALLOON_MAX_PAGES 8192
static PVOID sBalloonMdls[EVBALLOON_MAX_PAGES];
static int sBalloonNPages;
static struct HalCtx sBalloonCtx;
static struct BarMap sBalloonBars;
static struct HalTable sBalloonHal;
static volatile int sBalloonTarget = 0xffffffffu;

static VOID NTAPI
ev_balloon_thread(PVOID ctx)
{
	(void)ctx;
	for (;;) {
		u32 target;
		LARGE_INTEGER due;

		(void)virtio_balloon_config_actual();
		target = virtio_balloon_num_pages();
		if (target != (u32)sBalloonTarget) {
			sBalloonTarget = (int)target;
			ev_report("balloon target=%u actual=%u npages=%d\n",
				(unsigned)target, (unsigned)virtio_balloon_actual(),
				sBalloonNPages);
		}
		while (virtio_balloon_actual() < target &&
		    sBalloonNPages < EVBALLOON_MAX_PAGES) {
			PHYSICAL_ADDRESS lo, hi, zero;
			PMDL mdl;
			PPFN_NUMBER pfns;
			u32 pfn;
			int rc;

			lo.QuadPart = 0;
			hi.QuadPart = 0xFFFFFFFFULL;
			zero.QuadPart = 0;
			mdl = MmAllocatePagesForMdl(lo, hi, zero, PAGE_SIZE);
			if (mdl == NULL)
				break;
			if (MmGetMdlByteCount(mdl) < PAGE_SIZE) {
				MmFreePagesFromMdl(mdl);
				IoFreeMdl(mdl);
				break;
			}
			pfns = MmGetMdlPfnArray(mdl);
			pfn = (u32)pfns[0];
			rc = virtio_balloon_inflate(&pfn, 1);
			if (rc != 1) {
				ev_report("balloon inflate pfn=%u rc=%d\n",
					(unsigned)pfn, rc);
				MmFreePagesFromMdl(mdl);
				IoFreeMdl(mdl);
				break;
			}
			sBalloonMdls[sBalloonNPages++] = mdl;
		}
		while (virtio_balloon_actual() > target && sBalloonNPages > 0) {
			PMDL mdl = sBalloonMdls[sBalloonNPages - 1];
			PPFN_NUMBER pfns = MmGetMdlPfnArray(mdl);
			u32 pfn = (u32)pfns[0];
			int rc;

			rc = virtio_balloon_deflate(&pfn, 1);
			if (rc != 1) {
				ev_report("balloon deflate pfn=%u rc=%d\n",
					(unsigned)pfn, rc);
				break;
			}
			sBalloonNPages--;
			MmFreePagesFromMdl(mdl);
			IoFreeMdl(mdl);
		}
		due.QuadPart = -1000000LL; /* 100 ms */
		KeDelayExecutionThread(KernelMode, FALSE, &due);
	}
}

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
		/* Modern virtio BAR (BAR0 non-transitional, BAR1 transitional) is
		 * 0x4000 bytes: common 0x0, notify 0x1000, isr 0x2000, device 0x3000.
		 * Mapping only 0x1000 on BAR1 makes the first notify access fault. */
		/* All memory BARs are mapped as 0x4000: the modern virtio windows
		 * (common 0x0, notify 0x1000, isr 0x2000, device 0x3000) sit on
		 * BAR0 (non-transitional), BAR1 (transitional net) or BAR2
		 * (virtio-gpu); a 0x1000 mapping faults on the first notify. */
		size = 0x4000;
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


/* ================= EVRP over virtio-serial (files + exec + shutdown) =================
 *
 * A minimal host-side EVRP client can then drive files/commands/power without a userspace
 * agent.  Exec uses the NT native process APIs resolved through the SSDT (NtCreateUserProcess
 * is not exported from ntoskrnl.exe) as NtCreateUserProcess with suspended initial thread;
 * output is redirected by cmd.exe to temp files. */

typedef struct _RTL_USER_PROCESS_PARAMETERS0 {
	ULONG MaximumLength;
	ULONG Length;
	ULONG Flags;
	ULONG DebugFlags;
	HANDLE ConsoleHandle;
	ULONG ConsoleFlags;
	HANDLE StandardInput;
	HANDLE StandardOutput;
	HANDLE StandardError;
	struct { UNICODE_STRING DosPath; HANDLE Handle; } CurrentDirectory;
	UNICODE_STRING DllPath;
	UNICODE_STRING ImagePathName;
	UNICODE_STRING CommandLine;
	PVOID Environment;
	ULONG StartingX;
	ULONG StartingY;
	ULONG CountX;
	ULONG CountY;
	ULONG CountCharsX;
	ULONG CountCharsY;
	ULONG FillAttribute;
	ULONG WindowFlags;
	ULONG ShowWindowFlags;
	UNICODE_STRING WindowTitle;
	UNICODE_STRING DesktopInfo;
	UNICODE_STRING ShellInfo;
	UNICODE_STRING RuntimeData;
	BYTE CurrentDirectories[32 * (sizeof(UNICODE_STRING) + 2 * sizeof(USHORT) + sizeof(ULONG))];
	ULONG_PTR EnvironmentSize;
	ULONG_PTR EnvironmentVersion;
	PVOID PackageDependencyData;
	ULONG ProcessGroupId;
	ULONG LoaderThreads;
	/* Newer Win10/11 tail fields; build 10.0.26200 has header size 0x448. */
	UNICODE_STRING RedirectionDllName;
	UNICODE_STRING HeapPartitionName;
	ULONG_PTR DefaultThreadpoolCpuSetMasks;
	ULONG DefaultThreadpoolCpuSetMaskCount;
	ULONG DefaultThreadpoolThreadContextFlags;
	BYTE Reserved[4];
} RTL_USER_PROCESS_PARAMETERS0;

typedef struct _PS_ATTRIBUTE_X {
	ULONG_PTR Attribute;
	SIZE_T Size;
	union { ULONG_PTR Value; PVOID ValuePtr; };
	SIZE_T *ReturnLength;
} PS_ATTRIBUTE_X;

typedef struct _PS_ATTRIBUTE_LIST_X {
	SIZE_T TotalLength;
	PS_ATTRIBUTE_X Attributes[2];
} PS_ATTRIBUTE_LIST_X;

typedef struct _PS_CREATE_INFO_X {
	SIZE_T Size;
	ULONG State;
	union {
		struct { ULONG InitFlags; ACCESS_MASK AdditionalFileAccess; } Init;
		struct { HANDLE FileHandle; } FailSection;
		struct { USHORT DllCharacteristics; } ExeFormat;
		struct { HANDLE IFEOKey; } ExeName;
		struct {
			ULONG OutputFlags;
			HANDLE FileHandle;
			HANDLE SectionHandle;
			ULONGLONG UserProcessParametersNative;
			ULONG UserProcessParametersWow64;
			ULONG CurrentParameterFlags;
			ULONGLONG PebAddressNative;
			ULONG PebAddressWow64;
			ULONGLONG ManifestAddress;
			ULONG ManifestSize;
		} Success;
	};
} PS_CREATE_INFO_X;

typedef struct _PROCESS_BASIC_INFORMATION_X {
	PVOID Reserved1;
	PVOID PebBaseAddress;
	PVOID Reserved2[2];
	ULONG_PTR UniqueProcessId;
	PVOID Reserved3;
} PROCESS_BASIC_INFORMATION_X;

typedef struct _SDT_X {
	ULONG *ServiceTable;
	ULONG *Count;
	ULONG Limit;
	ULONG *ArgumentTable;
} SDT_X;

typedef struct _PEB_X {
	UCHAR InheritedAddressSpace;
	UCHAR ReadImageFileExecOptions;
	UCHAR BeingDebugged;
	UCHAR BitField;
	PVOID Mutant;
	PVOID ImageBaseAddress;
	PVOID Ldr;
	PVOID ProcessParameters;
	PVOID SubSystemData;
	PVOID ProcessHeap;
	PVOID FastPebLock;
} PEB_X;

static NTSTATUS (*gNtCreateUserProcess)(HANDLE *, HANDLE *, ACCESS_MASK, ACCESS_MASK,
	PVOID, PVOID, ULONG, ULONG, RTL_USER_PROCESS_PARAMETERS0 *, PS_CREATE_INFO_X *,
	PS_ATTRIBUTE_LIST_X *);
static NTSTATUS (*gNtResumeThread)(HANDLE, ULONG *);
static NTSTATUS (*gNtQueryInformationProcess)(HANDLE, ULONG, PVOID, ULONG, ULONG *);
static NTSTATUS (*gNtReadVirtualMemory)(HANDLE, PVOID, PVOID, SIZE_T, SIZE_T *);
static NTSTATUS (*gNtTerminateProcess)(HANDLE, NTSTATUS);
static NTSTATUS (*gNtShutdownSystem)(ULONG);
static int gNtReady;

/* tiny snprintf for the EVRP paths (no libc in the WDM shim) */
static int wfmt(char *out, size_t cap, const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	int n = ev_vwfmt(out, cap, fmt, ap);
	va_end(ap);
	return n;
}

static int gSsdtInit;
static SDT_X *gSsdt;
static PVOID gNtdllBase;

static SIZE_T gNtdllSize;
static HANDLE gNtdllSection;

extern BOOLEAN MmIsAddressValid(PVOID Address);
static SDT_X gFakeSdt;

struct WinExecRange { ULONG_PTR lo, hi; };
static struct WinExecRange gExec[24];
static int gExecCount;
static ULONG_PTR gKernelBase, gKernelSize;

static int
win_in_exec(ULONG_PTR p)
{
	for (int i = 0; i < gExecCount; i++)
		if (p >= gExec[i].lo && p < gExec[i].hi)
			return 1;
	return 0;
}

/* Validate that `table` is a KiServiceTable (array of 32-bit offsets that
 * decode into executable kernel sections).  The table may live in a pageable
 * section, so only bounds inside the kernel image are checked; plain reads of
 * pageable kernel memory are fine at PASSIVE_LEVEL. */
static int
win_service_table_plausible(ULONG_PTR table, int entries)
{
	if (!gKernelBase || table < gKernelBase ||
	    table + (ULONG_PTR)entries * 4 > gKernelBase + gKernelSize)
		return 0;
	if (!MmIsAddressValid((PVOID)table))
		return 0;
	const ULONG *t = (const ULONG *)table;
	for (int i = 0; i < entries; i++) {
		ULONG_PTR fn = table + (t[i] >> 4);
		if (!win_in_exec(fn))
			return 0;
	}
	return 1;
}

static void
win_init_kernel_ranges(void)
{
	if (gExecCount)
		return;
	extern PVOID RtlPcToFileHeader(PVOID, PVOID *);
	PVOID hdr = NULL;
	PVOID base = RtlPcToFileHeader((PVOID)&ZwClose, &hdr);
	if (!base || ((PIMAGE_DOS_HEADER)base)->e_magic != IMAGE_DOS_SIGNATURE)
		return;
	PIMAGE_DOS_HEADER dos = (PIMAGE_DOS_HEADER)base;
	PIMAGE_NT_HEADERS64 nt = (PIMAGE_NT_HEADERS64)((PUCHAR)base + dos->e_lfanew);
	gKernelBase = (ULONG_PTR)base;
	gKernelSize = nt->OptionalHeader.SizeOfImage;
	PIMAGE_SECTION_HEADER sec = IMAGE_FIRST_SECTION(nt);
	for (USHORT i = 0; i < nt->FileHeader.NumberOfSections && gExecCount < 24; i++, sec++) {
		ULONG ch = sec->Characteristics;
		if (ch & IMAGE_SCN_MEM_EXECUTE) {
			ULONG_PTR lo = (ULONG_PTR)base + sec->VirtualAddress;
			ULONG len = sec->Misc.VirtualSize;
			if (len) {
				gExec[gExecCount].lo = lo;
				gExec[gExecCount].hi = lo + len;
				gExecCount++;
			}
		}
	}
}

static int
win_sdt_plausible(ULONG_PTR sdtp)
{
	if (!gKernelBase || sdtp < gKernelBase || sdtp + 0x18 > gKernelBase + gKernelSize)
		return 0;
	/* SDT layout: ServiceTable (qword), Count, Limit (dword at +0x10), ArgumentTable. */
	ULONG_PTR st = *(ULONG_PTR *)sdtp;
	ULONG lim = *(ULONG *)(sdtp + 0x10);
	if (st < gKernelBase || st + 16 * 4 > gKernelBase + gKernelSize)
		return 0;
	if (lim < 0x100 || lim > 0x2000)
		return 0;
	return win_service_table_plausible(st, 16);
}

static ULONG_PTR
win_get_ssdt(void)
{
	win_init_kernel_ranges();
	if (!gExecCount || !gKernelBase)
		return 0;
	/* Classic path: KiSystemCall64 loads the service descriptor table with
	 * `lea r10, [rip+disp32]` (4C 8D 15) and then reads the (sign-extended)
	 * 32-bit relative service-table entry. */
	ULONGLONG lstar = __readmsr(0xc0000082);
	if (lstar && lstar >= gKernelBase && lstar < gKernelBase + gKernelSize) {
		UCHAR *b = (UCHAR *)(ULONG_PTR)lstar;
		for (int i = 0; i < 0x2000 - 8; i++) {
			if (b[i] == 0x4c && b[i + 1] == 0x8d && b[i + 2] == 0x15) {
				INT32 disp = *(INT32 *)(b + i + 3);
				ULONG_PTR target = (ULONG_PTR)(b + i + 7 + disp);
				if (win_sdt_plausible(target))
					return *(ULONG_PTR *)target;
			}
		}
	}
	/* Windows 11 25H2 (build 10.0.26200) uses KVA shadowing: LSTAR points at
	 * KiSystemCall64Shadow in KVASCODE which jumps into .text, and the syscall
	 * dispatcher loads KeServiceDescriptorTable from the CFGRO section
	 * (RVA 0x12018c0; entry +0x20 is the shadow SDT). */
	{
		ULONG_PTR sdt = gKernelBase + 0x12018c0;
		if (win_sdt_plausible(sdt))
			return *(ULONG_PTR *)sdt;
		ULONG_PTR sdt2 = gKernelBase + 0x12018e0;
		if (win_sdt_plausible(sdt2))
			return *(ULONG_PTR *)sdt2;
	}
	return 0;
}

static PVOID
win_get_export(PVOID base, const char *name)
{
	PIMAGE_DOS_HEADER dos = (PIMAGE_DOS_HEADER)base;
	if (dos->e_magic != IMAGE_DOS_SIGNATURE)
		return NULL;
	PIMAGE_NT_HEADERS64 nt = (PIMAGE_NT_HEADERS64)((PUCHAR)base + dos->e_lfanew);
	if (nt->Signature != IMAGE_NT_SIGNATURE)
		return NULL;
	ULONG rva = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT].VirtualAddress;
	if (!rva)
		return NULL;
	PIMAGE_EXPORT_DIRECTORY exp = (PIMAGE_EXPORT_DIRECTORY)((PUCHAR)base + rva);
	ULONG *names = (ULONG *)((PUCHAR)base + exp->AddressOfNames);
	USHORT *ords = (USHORT *)((PUCHAR)base + exp->AddressOfNameOrdinals);
	ULONG *funcs = (ULONG *)((PUCHAR)base + exp->AddressOfFunctions);
	for (ULONG i = 0; i < exp->NumberOfNames; i++) {
		const char *n = (const char *)((PUCHAR)base + names[i]);
		if (strcmp(n, name) == 0)
			return (PVOID)((PUCHAR)base + funcs[ords[i]]);
	}
	return NULL;
}

static ULONG
win_syscall_index(PVOID stub)
{
	PUCHAR p = (PUCHAR)stub;
	for (ULONG i = 0; i + 5 < 32; i++) {
		if (p[i] == 0xb8) {
			ULONG idx = *(ULONG *)(p + i + 1);
			if (idx < 0x2000)
				return idx;
		}
		if ((p[i] == 0x0f && p[i + 1] == 0x05) || p[i] == 0xc3)
			break;
	}
	return 0xffffffff;
}

static PVOID
win_ssdt_func(const char *name)
{
	if (!gSsdt)
		return NULL;
	PVOID stub = win_get_export(gNtdllBase, name);
	if (!stub)
		return NULL;
	ULONG idx = win_syscall_index(stub);
	if (idx == 0xffffffff || idx >= gSsdt->Limit)
		return NULL;
	LONG entry = (LONG)gSsdt->ServiceTable[idx];
	return (PVOID)((PUCHAR)gSsdt->ServiceTable + (entry >> 4));
}

static void
win_nt_init(void)
{
	if (gSsdtInit)
		return;
	gSsdtInit = 1;
	ULONG_PTR table = win_get_ssdt();
	if (!table) {
		ev_report("evrp exec: service descriptor table not found\n");
		gSsdtInit = 0;
		return;
	}
	/* locate the SDT structure from the service table pointer: scan the 32-bit
	 * word that equals our table address in the PRCB/kernel data is not reliable;
	 * instead decode entries relative to the table base and validate via known
	 * syscall index bounds later.  We use the table address directly. */
	UNICODE_STRING path;
	OBJECT_ATTRIBUTES oa;
	IO_STATUS_BLOCK iosb;
	HANDLE fh = NULL;
	RtlInitUnicodeString(&path, L"\\??\\C:\\Windows\\System32\\ntdll.dll");
	InitializeObjectAttributes(&oa, &path, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, NULL);
	NTSTATUS ost = ZwOpenFile(&fh, GENERIC_READ | SYNCHRONIZE, &oa, &iosb, FILE_SHARE_READ,
		FILE_SYNCHRONOUS_IO_NONALERT);
	if (!NT_SUCCESS(ost)) {
		RtlInitUnicodeString(&path, L"\\SystemRoot\\System32\\ntdll.dll");
		InitializeObjectAttributes(&oa, &path, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, NULL);
		ost = ZwOpenFile(&fh, GENERIC_READ | SYNCHRONIZE, &oa, &iosb, FILE_SHARE_READ,
			FILE_SYNCHRONOUS_IO_NONALERT);
	}
	if (!NT_SUCCESS(ost)) {
		gSsdtInit = 0;
		return;
	}
	InitializeObjectAttributes(&oa, NULL, OBJ_KERNEL_HANDLE, NULL, NULL);
	ost = ZwCreateSection(&gNtdllSection, SECTION_MAP_READ, &oa, NULL, PAGE_READONLY,
		SEC_IMAGE, fh);
	if (!NT_SUCCESS(ost)) {
		ZwClose(fh);
		gSsdtInit = 0;
		return;
	}
	ZwClose(fh);
	ost = ZwMapViewOfSection(gNtdllSection, ZwCurrentProcess(), &gNtdllBase, 0, 0,
		NULL, &gNtdllSize, ViewUnmap, 0, PAGE_READONLY);
	if (!NT_SUCCESS(ost)) {
		gSsdtInit = 0;
		return;
	}
	/* `table` is KiServiceTable (from the SDT); the SDT Limit field bounds indices. */
	gFakeSdt.ServiceTable = (ULONG *)table;
	gFakeSdt.Count = NULL;
	gFakeSdt.Limit = 0x2000;
	gFakeSdt.ArgumentTable = NULL;
	gSsdt = &gFakeSdt;
	gNtCreateUserProcess = (PVOID)win_ssdt_func("NtCreateUserProcess");
	gNtResumeThread = (PVOID)win_ssdt_func("NtResumeThread");
	gNtQueryInformationProcess = (PVOID)win_ssdt_func("NtQueryInformationProcess");
	gNtReadVirtualMemory = (PVOID)win_ssdt_func("NtReadVirtualMemory");
	gNtTerminateProcess = (PVOID)win_ssdt_func("NtTerminateProcess");
	gNtShutdownSystem = (PVOID)win_ssdt_func("NtShutdownSystem");
	if (gNtCreateUserProcess && gNtResumeThread && gNtQueryInformationProcess)
		gNtReady = 1;
}


/* Convert a guest path (DOS "C:\..." or NT "\??\C:\...") to a UNICODE_STRING. */
static int
w_to_unicode(const char *p, UNICODE_STRING *out)
{
	char tmp[600];
	const char *src = p;
	if (p[0] != '\\' && p[0] != '\0' && p[1] == ':') {
		tmp[0] = '\\'; tmp[1] = '?'; tmp[2] = '?'; tmp[3] = '\\';
		size_t l = strlen(p);
		if (l > sizeof(tmp) - 6)
			l = sizeof(tmp) - 6;
		memcpy(tmp + 4, p, l);
		tmp[4 + l] = '\0';
		src = tmp;
	}
	ANSI_STRING as;
	RtlInitAnsiString(&as, src);
	return NT_SUCCESS(RtlAnsiStringToUnicodeString(out, &as, TRUE));
}

static int32_t
w_read_file(void *ctx, const uint8_t *path, size_t plen, uint64_t off, uint8_t *buf, size_t len)
{
	(void)ctx;
	char p[512];
	if (ev_path(path, plen, p, sizeof(p)) < 0)
		return -22;
	UNICODE_STRING up;
	OBJECT_ATTRIBUTES oa;
	IO_STATUS_BLOCK iosb;
	HANDLE h = NULL;
	if (!w_to_unicode(p, &up))
		return -12;
	InitializeObjectAttributes(&oa, &up, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, NULL);
	NTSTATUS st = ZwCreateFile(&h, FILE_READ_DATA | SYNCHRONIZE, &oa, &iosb, NULL,
		FILE_ATTRIBUTE_NORMAL, FILE_SHARE_READ | FILE_SHARE_WRITE, FILE_OPEN,
		FILE_SYNCHRONOUS_IO_NONALERT | FILE_NON_DIRECTORY_FILE, NULL, 0);
	RtlFreeUnicodeString(&up);
	if (!NT_SUCCESS(st))
		return -2;
	LARGE_INTEGER offv;
	offv.QuadPart = (LONGLONG)off;
	st = ZwReadFile(h, NULL, NULL, NULL, &iosb, buf, (ULONG)len, &offv, NULL);
	ZwClose(h);
	if (!NT_SUCCESS(st))
		return -5;
	return (int32_t)iosb.Information;
}

static int32_t
w_write_file(void *ctx, const uint8_t *path, size_t plen, uint64_t off, const uint8_t *data, size_t len)
{
	(void)ctx;
	char p[512];
	if (ev_path(path, plen, p, sizeof(p)) < 0)
		return -22;
	UNICODE_STRING up;
	OBJECT_ATTRIBUTES oa;
	IO_STATUS_BLOCK iosb;
	HANDLE h = NULL;
	if (!w_to_unicode(p, &up))
		return -12;
	InitializeObjectAttributes(&oa, &up, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, NULL);
	/* Truncate only on the first chunk (offset 0): EVRP /put writes large files in 32 KiB
	 * chunks at increasing offsets, and overwriting on every chunk lost the earlier data. */
	NTSTATUS st = ZwCreateFile(&h, FILE_WRITE_DATA | SYNCHRONIZE, &oa, &iosb, NULL,
		FILE_ATTRIBUTE_NORMAL, FILE_SHARE_READ | FILE_SHARE_WRITE,
		off == 0 ? FILE_OVERWRITE_IF : FILE_OPEN_IF,
		FILE_SYNCHRONOUS_IO_NONALERT | FILE_NON_DIRECTORY_FILE, NULL, 0);
	RtlFreeUnicodeString(&up);
	if (!NT_SUCCESS(st))
		return -2;
	LARGE_INTEGER offv;
	offv.QuadPart = (LONGLONG)off;
	st = ZwWriteFile(h, NULL, NULL, NULL, &iosb, (PVOID)data, (ULONG)len, &offv, NULL);
	if (NT_SUCCESS(st)) {
		/* Force the write through the cache to disk: /put is used to stage boot scripts and
		 * drivers, and a later hard stop of the VM must not lose the file content. Use a
		 * separate IO_STATUS_BLOCK so the write byte count is preserved.
		 * Resolve ZwFlushBuffersFile at runtime: ReactOS x64 ntoskrnl does not export it
		 * (FreeLoader refuses to load a boot driver whose imports are unresolved). */
		typedef NTSTATUS (*ev_zwflush_fn)(HANDLE, PIO_STATUS_BLOCK);
		static ev_zwflush_fn sFlush;
		static int sFlushResolved;
		if (!sFlushResolved) {
			UNICODE_STRING fn;
			RtlInitUnicodeString(&fn, L"ZwFlushBuffersFile");
			sFlush = (ev_zwflush_fn)MmGetSystemRoutineAddress(&fn);
			sFlushResolved = 1;
		}
		if (sFlush) {
			IO_STATUS_BLOCK fiosb;
			memset(&fiosb, 0, sizeof(fiosb));
			(void)sFlush(h, &fiosb);
		}
	}
	ZwClose(h);
	if (!NT_SUCCESS(st))
		return -5;
	return (int32_t)iosb.Information;
}

static int32_t
w_stat_file(void *ctx, const uint8_t *path, size_t plen, uint64_t *size, uint32_t *mode,
	uint64_t *mtime, uint8_t *is_dir, uint8_t *symlink)
{
	(void)ctx;
	char p[512];
	if (ev_path(path, plen, p, sizeof(p)) < 0)
		return -22;
	UNICODE_STRING up;
	OBJECT_ATTRIBUTES oa;
	IO_STATUS_BLOCK iosb;
	HANDLE h = NULL;
	if (!w_to_unicode(p, &up))
		return -12;
	InitializeObjectAttributes(&oa, &up, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, NULL);
	NTSTATUS st = ZwCreateFile(&h, FILE_READ_ATTRIBUTES | SYNCHRONIZE, &oa, &iosb, NULL,
		FILE_ATTRIBUTE_NORMAL, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
		FILE_OPEN, FILE_SYNCHRONOUS_IO_NONALERT, NULL, 0);
	RtlFreeUnicodeString(&up);
	if (!NT_SUCCESS(st))
		return -2;
	BYTE stdbuf[64];
	BYTE basbuf[64];
	st = ZwQueryInformationFile(h, &iosb, stdbuf, sizeof(stdbuf), FileStandardInformation);
	if (!NT_SUCCESS(st)) { ZwClose(h); return -5; }
	FILE_STANDARD_INFORMATION *si = (FILE_STANDARD_INFORMATION *)stdbuf;
	*size = (uint64_t)si->EndOfFile.QuadPart;
	*is_dir = si->Directory ? 1 : 0;
	BYTE attrbuf[64];
	if (NT_SUCCESS(ZwQueryInformationFile(h, &iosb, attrbuf, sizeof(attrbuf),
		FileBasicInformation))) {
		FILE_BASIC_INFORMATION *bi = (FILE_BASIC_INFORMATION *)attrbuf;
		*mtime = (uint64_t)(bi->LastWriteTime.QuadPart / 10000000ULL) - 11644473600ULL;
		*symlink = (bi->FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) ? 1 : 0;
	} else {
		*mtime = 0;
		*symlink = 0;
	}
	*mode = si->Directory ? 0040755 : 0100644;
	ZwClose(h);
	return 0;
}

static int32_t
w_list_dir(void *ctx, const uint8_t *path, size_t plen, uint8_t *out, size_t cap)
{
	(void)ctx;
	char p[512];
	if (ev_path(path, plen, p, sizeof(p)) < 0)
		return -22;
	if (cap < 4)
		return -22;
	UNICODE_STRING up;
	OBJECT_ATTRIBUTES oa;
	IO_STATUS_BLOCK iosb;
	HANDLE h = NULL;
	if (!w_to_unicode(p, &up))
		return -12;
	InitializeObjectAttributes(&oa, &up, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, NULL);
	NTSTATUS st = ZwCreateFile(&h, FILE_LIST_DIRECTORY | SYNCHRONIZE, &oa, &iosb, NULL,
		FILE_ATTRIBUTE_DIRECTORY, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
		FILE_OPEN, FILE_SYNCHRONOUS_IO_NONALERT | FILE_DIRECTORY_FILE, NULL, 0);
	RtlFreeUnicodeString(&up);
	if (!NT_SUCCESS(st))
		return -2;
	BYTE *dbuf = (BYTE *)ExAllocatePoolWithTag(NonPagedPool, 4096, 'PRVE');
	if (!dbuf) { ZwClose(h); return -12; }
	size_t pos = 4;
	uint32_t count = 0;
	BOOLEAN first = TRUE;
	for (;;) {
		RtlZeroMemory(dbuf, 4096);
		st = ZwQueryDirectoryFile(h, NULL, NULL, NULL, &iosb, dbuf, 4096,
			FileDirectoryInformation, FALSE, NULL, first);
		first = FALSE;
		if (!NT_SUCCESS(st) || iosb.Information == 0)
			break;
		BYTE *q = dbuf;
		BOOLEAN more = TRUE;
		BOOLEAN stop = FALSE;
		while (more) {
			FILE_DIRECTORY_INFORMATION *di = (FILE_DIRECTORY_INFORMATION *)q;
			ULONG nl = di->FileNameLength / sizeof(WCHAR);
			char name[260];
			ULONG j;
			for (j = 0; j < nl && j < sizeof(name) - 1; j++)
				name[j] = (char)(di->FileName[j] & 0x7f);
			name[j] = 0;
			if (strcmp(name, ".") != 0 && strcmp(name, "..") != 0 && j > 0) {
				if (pos + 4 + j > cap) { more = FALSE; stop = TRUE; break; }
				uint32_t l = (uint32_t)j;
				memcpy(out + pos, &l, 4);
				pos += 4;
				memcpy(out + pos, name, j);
				pos += j;
				count++;
			}
			if (di->NextEntryOffset == 0)
				more = FALSE;
			else
				q += di->NextEntryOffset;
		}
		if (stop)
			break;
	}
	ExFreePoolWithTag(dbuf, 'PRVE');
	ZwClose(h);
	memcpy(out, &count, 4);
	return (int32_t)pos;
}

static int32_t w_delete_file(void *ctx, const uint8_t *path, size_t plen, uint8_t recursive);

static int32_t
w_delete_one(const char *p)
{
	UNICODE_STRING up;
	OBJECT_ATTRIBUTES oa;
	IO_STATUS_BLOCK iosb;
	HANDLE h = NULL;
	if (!w_to_unicode(p, &up))
		return -12;
	InitializeObjectAttributes(&oa, &up, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, NULL);
	NTSTATUS st = ZwCreateFile(&h, DELETE | SYNCHRONIZE, &oa, &iosb, NULL,
		FILE_ATTRIBUTE_NORMAL, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
		FILE_OPEN, FILE_SYNCHRONOUS_IO_NONALERT, NULL, 0);
	RtlFreeUnicodeString(&up);
	if (!NT_SUCCESS(st))
		return -2;
	BYTE disp[16];
	memset(disp, 0, sizeof(disp));
	FILE_DISPOSITION_INFORMATION *di = (FILE_DISPOSITION_INFORMATION *)disp;
	di->DeleteFile = TRUE;
	st = ZwSetInformationFile(h, &iosb, disp, sizeof(FILE_DISPOSITION_INFORMATION),
		FileDispositionInformation);
	ZwClose(h);
	return NT_SUCCESS(st) ? 0 : -5;
}

static int32_t
w_delete_file(void *ctx, const uint8_t *path, size_t plen, uint8_t recursive)
{
	char p[512];
	if (ev_path(path, plen, p, sizeof(p)) < 0)
		return -22;
	int32_t rc = w_delete_one(p);
	if (rc == 0 || !recursive)
		return rc;
	/* list then recurse */
	char *list = (char *)ExAllocatePoolWithTag(NonPagedPool, 4096, 'PRVE');
	if (!list)
		return -12;
	uint8_t names[4096];
	int32_t n = w_list_dir(ctx, path, plen, names, sizeof(names));
	if (n > 4) {
		uint32_t cnt;
		memcpy(&cnt, names, 4);
		size_t off = 4;
		for (uint32_t i = 0; i < cnt && off + 4 < (size_t)n; i++) {
			uint32_t l;
			memcpy(&l, names + off, 4);
			off += 4;
			if (off + l > (size_t)n)
				break;
			char sub[768];
			size_t a = strlen(p);
			if (a + 1 + l + 1 >= sizeof(sub)) { off += l; continue; }
			memcpy(sub, p, a); sub[a] = '\\';
			memcpy(sub + a + 1, names + off, l);
			sub[a + 1 + l] = 0;
			w_delete_file(ctx, (const uint8_t *)sub, a + 1 + l, 1);
			off += l;
		}
	}
	ExFreePoolWithTag(list, 'PRVE');
	rc = w_delete_one(p);
	return rc;
}

static int32_t
w_shutdown(void *ctx, uint8_t mode)
{
	(void)ctx;
	if (!gNtShutdownSystem)
		return -38;
	/* 0 = powerdown (ShutdownActionShutdown), 1 = halt, 2 = reboot (ShutdownActionRestart) */
	gNtShutdownSystem((mode == 2) ? 2 : 0);
	return 0;
}

#define EVPROC_MAX 16
typedef struct {
	int used;
	int fetched;
	int killed;
	int done;
	int32_t code;
	uint32_t id;
	uint32_t timeout_sec;
	uint32_t script_len;
	char script[EVEXEC_MAX_SCRIPT];
	uint8_t out[EVEXEC_MAX_OUT];
	uint32_t out_len;
	uint32_t out_off;
	uint8_t err[EVEXEC_MAX_ERR];
	uint32_t err_len;
	uint32_t err_off;
} WPROC;
static WPROC wprocs[EVPROC_MAX];
static uint32_t wseq;
static FAST_MUTEX wprocs_lock;
static PDEVICE_OBJECT sEvExecDev;

static void
win_utf8_to_utf16(const char *s, WCHAR *out, size_t capw)
{
	size_t o = 0;
	while (*s && o + 1 < capw) {
		unsigned char c = (unsigned char)*s++;
		if (c < 0x80) {
			out[o++] = (WCHAR)c;
		} else if ((c & 0xe0) == 0xc0 && *s) {
			out[o++] = (WCHAR)(((c & 0x1f) << 6) | ((unsigned char)*s++ & 0x3f));
		} else if ((c & 0xf0) == 0xe0 && s[0] && s[1]) {
			out[o++] = (WCHAR)(((c & 0x0f) << 12) | (((unsigned char)s[0] & 0x3f) << 6) |
				((unsigned char)s[1] & 0x3f));
			s += 2;
		} else {
			out[o++] = '?';
		}
	}
	out[o] = 0;
}

static WPROC*
w_find_job(uint32_t id)
{
	for (int i = 0; i < EVPROC_MAX; i++)
		if (wprocs[i].used && wprocs[i].id == id)
			return &wprocs[i];
	return NULL;
}

static NTSTATUS NTAPI
ev_exec_dispatch(PDEVICE_OBJECT dev, PIRP irp)
{
	PIO_STACK_LOCATION sp = IoGetCurrentIrpStackLocation(irp);
	NTSTATUS status = STATUS_INVALID_DEVICE_REQUEST;
	ULONG_PTR info = 0;
	(void)dev;

	if (sp->MajorFunction == IRP_MJ_CREATE || sp->MajorFunction == IRP_MJ_CLOSE ||
	    sp->MajorFunction == IRP_MJ_CLEANUP) {
		status = STATUS_SUCCESS;
	} else if (sp->MajorFunction == IRP_MJ_DEVICE_CONTROL) {
		ULONG code = sp->Parameters.DeviceIoControl.IoControlCode;
		ULONG in_len = sp->Parameters.DeviceIoControl.InputBufferLength;
		ULONG out_len = sp->Parameters.DeviceIoControl.OutputBufferLength;
		PVOID buf = irp->AssociatedIrp.SystemBuffer;
		if (!buf) {
			status = STATUS_INVALID_PARAMETER;
		} else if (code == EVEXEC_IOCTL_FETCH) {
			/* input: EVEXEC_JOB_DESC.requested id (0 = any pending); output: desc + script */
			if (in_len < sizeof(EVEXEC_JOB_DESC) || out_len < sizeof(EVEXEC_JOB_DESC)) {
				status = STATUS_BUFFER_TOO_SMALL;
			} else {
				uint32_t want = ((EVEXEC_JOB_DESC *)buf)->id;
				WPROC *job = NULL;
				ExAcquireFastMutex(&wprocs_lock);
				for (int i = 0; i < EVPROC_MAX; i++) {
					if (!wprocs[i].used || wprocs[i].fetched || wprocs[i].done)
						continue;
					if (want == 0 || wprocs[i].id == want) {
						job = &wprocs[i];
						break;
					}
				}
				if (!job) {
					ExReleaseFastMutex(&wprocs_lock);
					status = STATUS_NO_MORE_ENTRIES;
				} else if (out_len < sizeof(EVEXEC_JOB_DESC) + job->script_len) {
					ExReleaseFastMutex(&wprocs_lock);
					status = STATUS_BUFFER_TOO_SMALL;
				} else {
					EVEXEC_JOB_DESC d;
					d.id = job->id;
					d.timeout_sec = job->timeout_sec;
					d.script_len = job->script_len;
					d.reserved = 0;
					memcpy(buf, &d, sizeof(d));
					memcpy((uint8_t *)buf + sizeof(d), job->script, job->script_len);
					job->fetched = 1;
					info = sizeof(d) + job->script_len;
					ExReleaseFastMutex(&wprocs_lock);
					status = STATUS_SUCCESS;
				}
			}
		} else if (code == EVEXEC_IOCTL_OUTPUT) {
			if (in_len < sizeof(EVEXEC_OUTPUT_HDR)) {
				status = STATUS_INVALID_PARAMETER;
			} else {
				EVEXEC_OUTPUT_HDR h;
				memcpy(&h, buf, sizeof(h));
				if (h.len > in_len - sizeof(EVEXEC_OUTPUT_HDR))
					h.len = in_len - sizeof(EVEXEC_OUTPUT_HDR);
				ExAcquireFastMutex(&wprocs_lock);
				WPROC *job = w_find_job(h.id);
				if (!job) {
					status = STATUS_NOT_FOUND;
				} else {
					uint8_t *dst = (h.stream == 1) ? job->err : job->out;
					uint32_t *len = (h.stream == 1) ? &job->err_len : &job->out_len;
					uint32_t cap = (h.stream == 1) ? EVEXEC_MAX_ERR : EVEXEC_MAX_OUT;
					uint32_t room = cap - *len;
					uint32_t n = h.len < room ? h.len : room;
					if (n)
						memcpy(dst + *len, (uint8_t *)buf + sizeof(h), n);
					*len += n;
					status = STATUS_SUCCESS;
				}
				ExReleaseFastMutex(&wprocs_lock);
			}
		} else if (code == EVEXEC_IOCTL_DONE) {
			if (in_len < sizeof(EVEXEC_DONE)) {
				status = STATUS_INVALID_PARAMETER;
			} else {
				EVEXEC_DONE d;
				memcpy(&d, buf, sizeof(d));
				ExAcquireFastMutex(&wprocs_lock);
				WPROC *job = w_find_job(d.id);
				if (!job) {
					status = STATUS_NOT_FOUND;
				} else {
					job->done = 1;
					job->code = d.code;
					status = STATUS_SUCCESS;
				}
				ExReleaseFastMutex(&wprocs_lock);
			}
		} else if (code == EVEXEC_IOCTL_KILLED) {
			if (in_len < sizeof(EVEXEC_KILLED)) {
				status = STATUS_INVALID_PARAMETER;
			} else {
				EVEXEC_KILLED k;
				memcpy(&k, buf, sizeof(k));
				ExAcquireFastMutex(&wprocs_lock);
				WPROC *job = w_find_job(k.id);
				k.killed = (job && job->killed) ? 1 : 0;
				ExReleaseFastMutex(&wprocs_lock);
				if (out_len >= sizeof(k)) {
					memcpy(buf, &k, sizeof(k));
					info = sizeof(k);
					status = STATUS_SUCCESS;
				} else {
					status = STATUS_BUFFER_TOO_SMALL;
				}
			}
		}
	}
	irp->IoStatus.Status = status;
	irp->IoStatus.Information = info;
	IofCompleteRequest(irp, IO_NO_INCREMENT);
	return status;
}

static void
ev_exec_create_device(PDRIVER_OBJECT driver)
{
	UNICODE_STRING devname, symname;
	PDEVICE_OBJECT dev = NULL;
	NTSTATUS st;

	ExInitializeFastMutex(&wprocs_lock);
	RtlInitUnicodeString(&devname, EVEXEC_DEVICE_NAME);
	RtlInitUnicodeString(&symname, EVEXEC_SYMLINK_NAME);
	st = IoCreateDevice(driver, 0, &devname, FILE_DEVICE_UNKNOWN, 0, FALSE, &dev);
	if (!NT_SUCCESS(st)) {
		ev_diag("exec: IoCreateDevice failed\n");
		return;
	}
	dev->Flags |= DO_BUFFERED_IO;
	sEvExecDev = dev;
	driver->MajorFunction[IRP_MJ_CREATE] = ev_exec_dispatch;
	driver->MajorFunction[IRP_MJ_CLOSE] = ev_exec_dispatch;
	driver->MajorFunction[IRP_MJ_CLEANUP] = ev_exec_dispatch;
	driver->MajorFunction[IRP_MJ_DEVICE_CONTROL] = ev_exec_dispatch;
	st = IoCreateSymbolicLink(&symname, &devname);
	if (!NT_SUCCESS(st))
		ev_diag("exec: IoCreateSymbolicLink failed\n");
}

static void
ev_exec_destroy_device(void)
{
	UNICODE_STRING symname;
	if (!sEvExecDev)
		return;
	RtlInitUnicodeString(&symname, EVEXEC_SYMLINK_NAME);
	IoDeleteSymbolicLink(&symname);
	IoDeleteDevice(sEvExecDev);
	sEvExecDev = NULL;
}

static int32_t
w_proc_spawn(void *ctx, const uint8_t *shell, size_t shell_len,
	const struct EvrpStr *argv, size_t argc, const uint8_t *cwd, size_t cwd_len,
	const struct EvrpStr *env, size_t envc, uint32_t timeout_sec, uint64_t *out_pid)
{
	(void)ctx;
	int slot = -1;
	for (int i = 0; i < EVPROC_MAX; i++)
		if (!wprocs[i].used) { slot = i; break; }
	if (slot < 0) {
		/* All slots are allocated: reclaim one whose job already finished (the guest
		 * worker reported DONE but the host never polled its exit state, e.g. after a
		 * host-side timeout). Without this the table leaks and EXEC fails with -12
		 * after EVPROC_MAX jobs. */
		for (int i = 0; i < EVPROC_MAX; i++)
			if (wprocs[i].used && wprocs[i].done) { slot = i; break; }
	}
	if (slot < 0)
		return -12;
	WPROC *job = &wprocs[slot];
	memset(job, 0, sizeof(*job));

	/* Compose a cmd.exe batch script: env, cd, then the shell or argv. */
	char *bat = job->script;
	size_t bl = 0, cap = EVEXEC_MAX_SCRIPT;
	#define BATC(s) do { size_t _n = strlen(s); if (bl + _n + 4 < cap) { memcpy(bat + bl, s, _n); bl += _n; } } while (0)
	BATC("@echo off\r\n");
	for (size_t i = 0; i < envc; i++) {
		char ek[528];
		size_t k = env[i].len < sizeof(ek) - 8 ? env[i].len : sizeof(ek) - 8;
		ek[0] = 's'; ek[1] = 'e'; ek[2] = 't'; ek[3] = ' '; ek[4] = '"';
		memcpy(ek + 5, env[i].p, k);
		ek[5 + k] = '"'; ek[6 + k] = '\r'; ek[7 + k] = '\n';
		if (bl + 8 + k < cap) { memcpy(bat + bl, ek, 8 + k); bl += 8 + k; }
	}
	if (cwd_len > 0 && cwd_len < 260) {
		char cd[300];
		size_t k = cwd_len < sizeof(cd) - 1 ? cwd_len : sizeof(cd) - 1;
		memcpy(cd, cwd, k); cd[k] = 0;
		char line[340];
		int ln = wfmt(line, sizeof(line), "cd /d \"%s\"\r\n", cd);
		if (ln > 0 && bl + (size_t)ln + 4 < cap) { memcpy(bat + bl, line, (size_t)ln); bl += (size_t)ln; }
	}
	if (shell_len > 0) {
		size_t k = shell_len < cap - bl - 8 ? shell_len : cap - bl - 8;
		for (size_t i = 0; i < k; i++) {
			if (shell[i] == '\n' && (i == 0 || shell[i - 1] != '\r'))
				bat[bl++] = '\r';
			bat[bl++] = (char)shell[i];
		}
		bat[bl++] = '\r'; bat[bl++] = '\n';
	} else if (argc > 0) {
		for (size_t i = 0; i < argc && bl + 8 < cap; i++) {
			size_t k = argv[i].len;
			if (bl + k + 8 >= cap) break;
			memcpy(bat + bl, argv[i].p, k);
			bl += k;
			bat[bl++] = ' ';
		}
		bat[bl++] = '\r'; bat[bl++] = '\n';
	} else {
		return -22;
	}
	#undef BATC
	job->script_len = (uint32_t)bl;
	job->timeout_sec = timeout_sec;
	job->id = ++wseq;
	job->used = 1;
	*out_pid = job->id;
	__asm__ __volatile__("" ::: "memory");
	return 0;
}

static int32_t
w_proc_poll(void *ctx, uint64_t pid, uint8_t *out, size_t outcap, size_t *outlen,
	uint8_t *err, size_t errcap, size_t *errlen, uint8_t *exited, int32_t *code, int32_t *sig)
{
	(void)ctx;
	*outlen = 0;
	*errlen = 0;
	*exited = 0;
	*code = 0;
	*sig = 0;
	ExAcquireFastMutex(&wprocs_lock);
	WPROC *job = w_find_job((uint32_t)pid);
	if (job) {
		uint32_t n = job->out_len - job->out_off;
		if (n > outcap) n = (uint32_t)outcap;
		if (n) {
			memcpy(out, job->out + job->out_off, n);
			job->out_off += n;
		}
		*outlen = n;
		n = job->err_len - job->err_off;
		if (n > errcap) n = (uint32_t)errcap;
		if (n) {
			memcpy(err, job->err + job->err_off, n);
			job->err_off += n;
		}
		*errlen = n;
		*exited = (uint8_t)job->done;
		*code = job->code;
		/* The exited state is consumed by the host's JOB/EXEC_STATUS poll; free the slot
		 * so long-lived guests do not exhaust the static job table. */
		if (job->done)
			job->used = 0;
	}
	ExReleaseFastMutex(&wprocs_lock);
	return job ? 0 : -3;
}

static int32_t
w_proc_kill(void *ctx, uint64_t pid)
{
	(void)ctx;
	ExAcquireFastMutex(&wprocs_lock);
	WPROC *job = w_find_job((uint32_t)pid);
	if (job)
		job->killed = 1;
	ExReleaseFastMutex(&wprocs_lock);
	return job ? 0 : -3;
}

static int sEvioGpuReady = 0;

/* Forward EVRP SET_DISPLAY to the evio-gpu WDDM miniport (evio-gpu.sys) through its control
 * device \??\EvioGpuCtl: the miniport advertises the requested mode as the preferred DMM mode
 * and pulses child-connect status, so the Windows display stack commits the mode through
 * CommitVidPn and the miniport resizes the virtio-gpu scanout to the pinned mode.  Returns 0
 * when the miniport accepted the request. */
static int32_t
w_evio_gpu_ctl_resize(uint32_t width, uint32_t height)
{
	UNICODE_STRING sym;
	OBJECT_ATTRIBUTES oa;
	IO_STATUS_BLOCK iosb;
	HANDLE h = NULL;
	NTSTATUS st;
	uint32_t in[2];

	RtlInitUnicodeString(&sym, L"\\??\\EvioGpuCtl");
	InitializeObjectAttributes(&oa, &sym, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, NULL);
	st = ZwOpenFile(&h, FILE_READ_DATA | FILE_WRITE_DATA | SYNCHRONIZE, &oa, &iosb,
	    FILE_SHARE_READ | FILE_SHARE_WRITE, FILE_SYNCHRONOUS_IO_NONALERT);
	if (!NT_SUCCESS(st))
		return -19;
	in[0] = width;
	in[1] = height;
	memset(&iosb, 0, sizeof(iosb));
	/* CTL_CODE(FILE_DEVICE_UNKNOWN=0x22, 0x801, METHOD_BUFFERED=0, FILE_ANY_ACCESS=0) */
	st = ZwDeviceIoControlFile(h, NULL, NULL, NULL, &iosb,
	    (0x22 << 16) | (0x801 << 2), in, sizeof(in), in, sizeof(in));
	ZwClose(h);
	if (!NT_SUCCESS(st))
		return -19;
	ev_report("evio-gpu: DMM mode change requested -> %ux%u\n",
	    (unsigned)width, (unsigned)height);
	return 0;
}

/* EVRP SET_DISPLAY: when no evio-gpu WDDM miniport is bound (evcore itself is the only
 * virtio-gpu user, e.g. a headless guest), re-init the GPU, resize the scanout and keep it alive
 * for the host to read. */
static int32_t w_set_display(void *ctx, uint32_t width, uint32_t height)
{
	(void)ctx;
	/* evio-gpu WDDM miniport bound: go through the Windows display stack (DMM). */
	if (w_evio_gpu_ctl_resize(width, height) == 0)
		return 0;
	if (!sEvioGpuReady) {
		struct BarMap bars;
		memset(&bars, 0, sizeof(bars));
		map_bars(&sEvHalCtx, &bars);
		if (virtio_gpu_init_pci(&sEvHal, &bars) != 0)
			return -19;
		if (virtio_gpu_framebuffer_init(width, height) != 0) {
			virtio_gpu_shutdown();
			return -19;
		}
		sEvioGpuReady = 1;
	}
	int32_t rc = virtio_gpu_resize(width, height);
	if (rc == 0)
		ev_report("evio-gpu: external resize -> %ux%u\n",
		    (unsigned)virtio_gpu_width(), (unsigned)virtio_gpu_height());
	return rc;
}

/* ---- native virtio-rng: inject entropy into the Windows CNG entropy pool ----
 *
 * cng.sys (boot-start, always loaded) exports the entropy APIs used by tpm.sys:
 *   0: NTSTATUS EntropyRegisterSource(PVOID *handle, ULONG type, PCWSTR name)
 *   1: NTSTATUS EntropyProvideData(PVOID handle, PVOID data, ULONG bytes, ULONG entropy)
 * The handle is a "NtrpSryc" tagged context.  Resolve cng.sys through the
 * exported PsLoadedModuleList (ntoskrnl) and its export table in memory. */

typedef struct _EV_LIST_ENTRY { struct _EV_LIST_ENTRY *Flink, *Blink; } EV_LIST_ENTRY;
typedef struct _EV_UNICODE_STRING { USHORT Length, MaximumLength; PWSTR Buffer; } EV_UNICODE_STRING;

/* Minimal in-memory PE export lookup. */
static PVOID
ev_pe_export(PVOID base, const char *name)
{
	PIMAGE_DOS_HEADER dos = (PIMAGE_DOS_HEADER)base;
	if (!base || dos->e_magic != IMAGE_DOS_SIGNATURE)
		return NULL;
	PIMAGE_NT_HEADERS64 nt = (PIMAGE_NT_HEADERS64)((PUCHAR)base + dos->e_lfanew);
	if (nt->Signature != IMAGE_NT_SIGNATURE || nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC)
		return NULL;
	IMAGE_DATA_DIRECTORY dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];
	if (!dir.VirtualAddress || !dir.Size)
		return NULL;
	PIMAGE_EXPORT_DIRECTORY exp = (PIMAGE_EXPORT_DIRECTORY)((PUCHAR)base + dir.VirtualAddress);
	if (!MmIsAddressValid(exp))
		return NULL;
	PULONG names = (PULONG)((PUCHAR)base + exp->AddressOfNames);
	PUSHORT ords = (PUSHORT)((PUCHAR)base + exp->AddressOfNameOrdinals);
	PULONG funcs = (PULONG)((PUCHAR)base + exp->AddressOfFunctions);
	for (ULONG i = 0; i < exp->NumberOfNames; i++) {
		const char *n = (const char *)((PUCHAR)base + names[i]);
		if (!MmIsAddressValid((PVOID)n))
			continue;
		const char *a = n, *b = name;
		while (*a && *b && *a == *b) { a++; b++; }
		if (*a == 0 && *b == 0) {
			ULONG rva = funcs[ords[i]];
			if (!rva)
				return NULL;
			return (PVOID)((PUCHAR)base + rva);
		}
	}
	return NULL;
}

static PVOID
ev_loaded_module(const char *wanted)
{
	extern PVOID RtlPcToFileHeader(PVOID, PVOID *);
	PVOID hdr = NULL;
	PVOID ntbase = RtlPcToFileHeader((PVOID)&ZwClose, &hdr);
	if (!ntbase)
		return NULL;
	EV_LIST_ENTRY *head = (EV_LIST_ENTRY *)ev_pe_export(ntbase, "PsLoadedModuleList");
	if (!head || !MmIsAddressValid(head))
		return NULL;
	EV_LIST_ENTRY *cur = head->Flink;
	for (int guard = 0; guard < 512 && cur && cur != head; guard++) {
		if (!MmIsAddressValid(cur))
			break;
		PUCHAR ent = (PUCHAR)cur;
		PVOID dll = *(PVOID *)(ent + 0x30);
		EV_UNICODE_STRING *us = (EV_UNICODE_STRING *)(ent + 0x58);
		if (dll && us->Buffer && us->Length && MmIsAddressValid(us->Buffer)) {
			char nm[64];
			ULONG j = 0;
			for (ULONG i = 0; i < us->Length / 2 && j + 1 < sizeof(nm); i++) {
				WCHAR c = us->Buffer[i];
				if (c == L'.' && i + 4 < us->Length / 2) {
					/* keep the base name only */
				}
				if (c < 128)
					nm[j++] = (char)c;
			}
			nm[j] = 0;
			if (strstr(nm, wanted) != NULL)
				return dll;
		}
		cur = cur->Flink;
	}
	return NULL;
}
/* evio control plane (channel 0) callbacks: no ctx parameter. */
static int32_t w_ctrl_set_display(uint32_t width, uint32_t height)
{
	return w_set_display(NULL, width, height);
}

static void w_ctrl_get_display(uint32_t *width, uint32_t *height)
{
	uint32_t w = 0, h = 0;
	if (sEvioGpuReady) {
		w = virtio_gpu_width();
		h = virtio_gpu_height();
	}
	if (width) *width = w;
	if (height) *height = h;
}

/* Phase G: forward VOLUME_ADD/REMOVE to the evio-blk StorPort miniport control device
 * \??\EvioBlkCtl (IOCTLs 0x00222400 add / 0x00222404 remove; struct {u32 volume; u32 ro; u64
 * sectors}). Returns 0 when the miniport accepted it, -19 when no evio-blk driver is bound. */
static int32_t w_ctrl_volume(uint32_t volume, uint64_t sectors, uint8_t read_only, uint8_t add)
{
	UNICODE_STRING sym;
	OBJECT_ATTRIBUTES oa;
	IO_STATUS_BLOCK iosb;
	HANDLE h = NULL;
	NTSTATUS st;
	uint64_t req[2];

	RtlInitUnicodeString(&sym, L"\\??\\EvioBlkCtl");
	InitializeObjectAttributes(&oa, &sym, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, NULL);
	st = ZwOpenFile(&h, FILE_READ_DATA | FILE_WRITE_DATA | SYNCHRONIZE, &oa, &iosb,
	    FILE_SHARE_READ | FILE_SHARE_WRITE, FILE_SYNCHRONOUS_IO_NONALERT);
	if (!NT_SUCCESS(st))
		return -19;
	req[0] = (uint64_t)volume | ((uint64_t)(read_only ? 1 : 0) << 32);
	req[1] = sectors;
	memset(&iosb, 0, sizeof(iosb));
	/* CTL_CODE(FILE_DEVICE_UNKNOWN=0x22, 0x900|(add?0:1), METHOD_BUFFERED=0, FILE_ANY_ACCESS=0) */
	st = ZwDeviceIoControlFile(h, NULL, NULL, NULL, &iosb,
	    (0x22 << 16) | ((add ? 0x900 : 0x901) << 2), req, sizeof(req), req, sizeof(req));
	ZwClose(h);
	if (!NT_SUCCESS(st))
		return -19;
	ev_report("evio-blk: VOLUME_%s id=%u sectors=%llu\n", add ? "ADD" : "REMOVE",
	    (unsigned)volume, (unsigned long long)sectors);
	return 0;
}

/* Phase H: forward PORT_ADD/REMOVE to the evio-net NDIS miniport control device
 * \??\EvioNetCtl (IOCTLs 0x00224400 add / 0x00224404 remove / 0x00224408 list; struct
 * {u32 port; u8 mac[6]; u8 pad[2]}). Returns 0 when evio-net accepted it, -19 when no
 * evio-net driver is bound. */
static int32_t w_ctrl_port(uint32_t port, const uint8_t *mac, uint8_t add)
{
	UNICODE_STRING sym;
	OBJECT_ATTRIBUTES oa;
	IO_STATUS_BLOCK iosb;
	HANDLE h = NULL;
	NTSTATUS st;
	uint64_t req[2];

	RtlInitUnicodeString(&sym, L"\\??\\EvioNetCtl");
	InitializeObjectAttributes(&oa, &sym, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, NULL);
	st = ZwOpenFile(&h, FILE_READ_DATA | FILE_WRITE_DATA | SYNCHRONIZE, &oa, &iosb,
	    FILE_SHARE_READ | FILE_SHARE_WRITE, FILE_SYNCHRONOUS_IO_NONALERT);
	if (!NT_SUCCESS(st))
		return -19;
	req[0] = 0;
	req[1] = 0;
	((uint32_t *)&req[0])[0] = port;
	if (mac && add)
		memcpy((uint8_t *)&req[0] + 4, mac, 6);
	memset(&iosb, 0, sizeof(iosb));
	/* CTL_CODE(FILE_DEVICE_UNKNOWN=0x22, 0x910 add / 0x911 remove, METHOD_BUFFERED, FILE_ANY_ACCESS) */
	st = ZwDeviceIoControlFile(h, NULL, NULL, NULL, &iosb,
	    (0x22 << 16) | ((add ? 0x910 : 0x911) << 2), req, sizeof(req), req, sizeof(req));
	ZwClose(h);
	if (!NT_SUCCESS(st))
		return -19;
	ev_report("evio-net: PORT_%s id=%u\n", add ? "ADD" : "REMOVE", (unsigned)port);
	return 0;
}

static struct FileOpsTable sEvrpOps = {
	NULL,
	w_read_file, w_write_file, w_stat_file, w_list_dir, w_delete_file,
	w_proc_spawn, w_proc_poll, w_proc_kill, w_shutdown, w_set_display, NULL, NULL, NULL, NULL, NULL,
};

static int sEvrpStarted = 0;

static int sEvioRpc = 0;

static VOID NTAPI
ev_rpc_thread(PVOID ctx)
{
	(void)ctx;
	for (;;) {
		evio_channel_poll();
		virtio_rpc_poll_evio();
		/* Poll in a short spin instead of KeDelayExecutionThread: on ReactOS x64 the
		 * relative timer wakeup was never observed to fire for a boot-start thread. */
		KeStallExecutionProcessor(200);
	}
}

/* ReactOS x64 detection for the boot-start EVRP workaround: its ntoskrnl does not export
 * ZwFlushBuffersFile (Windows does). */
static int ev_is_reactos(void)
{
	UNICODE_STRING fn;
	RtlInitUnicodeString(&fn, L"ZwFlushBuffersFile");
	return MmGetSystemRoutineAddress(&fn) == NULL;
}

/* ReactOS x64 + easy-hypervisor: after the boot-start drivers finish, the kernel does not
 * schedule new system threads (measured: PsCreateSystemThread succeeds but the thread
 * never runs), so the EVRP server must be driven from the boot-start context itself.
 * Poll forever here; the guest stays at boot-start but EVRP works. On QEMU/Windows the
 * thread path is used and this is not entered. */
static void ev_rpc_poll_forever(void)
{
	for (;;) {
		evio_channel_poll();
		virtio_rpc_poll_evio();
		KeStallExecutionProcessor(200);
	}
}

static void run_device(struct HalCtx *c, u16 did)
{
	struct BarMap bars;
	u32 type = did == 0x1000 ? 1u : (u32)(did - 0x1040);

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
		struct EvioNetTest r;
		ev_net_selftest(&sHal, &bars, &r);
		ev_report("net id=%04x feats=0x%llx mac=%02x:%02x:%02x:%02x:%02x:%02x link=%d tx=%d rx=%d -> NET_TEST %s\n",
			(unsigned)did, (unsigned long long)r.feats, r.mac[0], r.mac[1],
			r.mac[2], r.mac[3], r.mac[4], r.mac[5], (int)r.link_up,
			(int)r.tx_rc, (int)r.rx_rc, r.pass ? "PASS" : "FAIL");
	} else if (type == 2) {
		struct EvioBlkTest r;
		ev_blk_selftest(&sHal, &bars, "BLK-WRITE-TEST-WINDOWS-OS!", &r);
		ev_report("blk id=%04x init=%d cap=%llu blksize=%u feats=0x%llx read0=%d write=%d flush=%d readback=%d data=%s -> BLK_TEST %s\n",
			(unsigned)did, (int)r.init_rc, (unsigned long long)r.cap, (unsigned)r.blksize,
			(unsigned long long)r.feats, (int)r.rn, (int)r.wn, (int)r.fl,
			(int)r.rn2, r.data, r.pass ? "PASS" : "FAIL");
	} else if (type == 3) {
		/* virtio-serial is a console/port device only: EVRP is served on evio-channel
		 * (1af4:106a) in evio mode.  Do not start the shared RPC server here. */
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
		/* Register as a native entropy source: keep the device up and feed
		 * virtio-rng bytes into the CNG entropy pool (cng.sys). */
		sRngHal = sHal;
		sRngCtx = *c;
		sRngBars = bars;
		sRngHal.ctx = &sRngCtx;
		if (virtio_rng_init_pci_inst(0, &sRngHal, &sRngBars) == 0) {
			PVOID cng = ev_loaded_module("cng.sys");
			EvEntropyRegisterSourceFn reg = cng ?
				(EvEntropyRegisterSourceFn)ev_pe_export(cng, "EntropyRegisterSource") : NULL;
			EvEntropyProvideDataFn prov = cng ?
				(EvEntropyProvideDataFn)ev_pe_export(cng, "EntropyProvideData") : NULL;
			NTSTATUS st = STATUS_NOT_FOUND;
			if (reg && prov) {
				static WCHAR srcname[] = L"Easy Hypervisor virtio-rng";
				st = reg(&sRngCngHandle, 1, srcname);
				if (NT_SUCCESS(st) && sRngCngHandle) {
					sRngProvide = prov;
					/* Feed one batch now to prove the path works. */
					u8 seed[64];
					int n = -1;
					for (int k = 0; k < 100 && n <= 0; k++) {
						n = virtio_rng_read_inst(0, seed, sizeof(seed));
						if (n <= 0)
							h_delay_us(c, 1000);
					}
					NTSTATUS fst = STATUS_UNSUCCESSFUL;
					if (n > 0)
						fst = prov(sRngCngHandle, seed, (ULONG)n, (ULONG)n * 8);
					ev_report("virtio-rng entropy source registered with CNG (reg=0x%08x feed=0x%08x n=%d)\n",
						(unsigned)st, (unsigned)fst, n);
					st = fst;
				} else {
					ev_report("virtio-rng EntropyRegisterSource failed 0x%08x\n", (unsigned)st);
				}
			} else {
				ev_report("virtio-rng: cng.sys entropy exports not found (cng=%p)\n", cng);
			}
			if (NT_SUCCESS(st) && sRngProvide != NULL) {
				HANDLE rth = NULL;
				if (NT_SUCCESS(PsCreateSystemThread(&rth, THREAD_ALL_ACCESS, NULL,
					NULL, NULL, ev_rng_thread, NULL))) {
					ZwClose(rth);
					sEvKeepBars = 1;
					ev_report("virtio-rng registered as native CNG entropy source\n");
				} else {
					virtio_rng_shutdown_inst(0);
				}
			} else {
				virtio_rng_shutdown_inst(0);
			}
		}
	} else if (type == 5) {
		struct EvBalloonTest r;
		ev_balloon_selftest(&sHal, &bars, &r);
		ev_report("balloon id=%04x feats=0x%llx num=%u inf=%d actual_inf=%u def=%d actual_def=%u -> BALLOON_TEST %s\n",
			(unsigned)did, (unsigned long long)r.feats, (unsigned)r.num_pages,
			(int)r.inf_rc, (unsigned)r.actual_after_inf, (int)r.def_rc,
			(unsigned)r.actual_after_def, r.pass ? "PASS" : "FAIL");
		/* Register as a native balloon device: keep the device up and follow the
		 * config num_pages target from a system thread. */
		sBalloonCtx = *c;
		sBalloonBars = bars;
		sBalloonHal = sHal;
		sBalloonHal.ctx = &sBalloonCtx;
		if (virtio_balloon_init_pci(&sBalloonHal, &sBalloonBars) == 0) {
			HANDLE bth = NULL;
			sBalloonNPages = 0;
			sBalloonTarget = -1;
			if (NT_SUCCESS(PsCreateSystemThread(&bth, THREAD_ALL_ACCESS, NULL,
				NULL, NULL, ev_balloon_thread, NULL))) {
				ZwClose(bth);
				sEvKeepBars = 1;
				ev_report("virtio-balloon registered as native balloon device\n");
			} else {
				virtio_balloon_shutdown();
			}
		}
	} else if (type == 18) {
		struct EvInputTest r;
		ev_input_selftest(&sHal, &bars, &r);
		ev_report("input id=%04x name=\"%s\" has_key=%d feats=0x%llx -> INPUT_TEST %s\n",
			(unsigned)did, r.name, r.has_key, (unsigned long long)r.feats,
			r.pass ? "PASS" : "FAIL");
	} else if (type == 16) {
		struct EvioGpuTest r;
		struct HalTable ghal = sHal;
		ghal.ctx = c;
		ev_gpu_selftest(&ghal, &bars, &r);
		ev_report("gpu id=%04x init=%d feats=0x%llx disp_rc=%d disp=%ux%u fb_rc=%d fb=%ux%u flush=%d -> GPU_TEST %s\n",
			(unsigned)did, (int)r.init_rc, (unsigned long long)r.feats,
			(int)r.disp_rc, (unsigned)r.disp_w, (unsigned)r.disp_h,
			(int)r.fb_rc, (unsigned)r.width, (unsigned)r.height,
			(int)r.flush_rc, r.pass ? "PASS" : "FAIL");
	} else if (type == 25) {
		struct EvSndTest r;
		ev_snd_selftest(&sHal, &bars, &r);
		ev_report("snd id=%04x streams=%u dir=%u setup=%d play=%d -> SND_TEST %s\n",
			(unsigned)did, (unsigned)r.streams, (unsigned)r.direction,
			(int)r.setup_rc, (int)r.play_rc, r.pass ? "PASS" : "FAIL");
	} else if (type == 42) {
		struct EvEvioTest r;
		ev_evio_selftest(&sHal, &bars, &r);
		ev_report("evio-channel id=%04x state=%d send=%d recv=%d data=%.32s -> EVIO_CHANNEL_TEST %s\n",
			(unsigned)did, (int)r.state, (int)r.send_rc, (int)r.recv_rc, r.data,
			r.ch_pass ? "PASS" : "FAIL");
		/* EVRP over evio-channel: the private evio device replaces virtio-serial as the
		 * primary host<->guest control channel. Keep the BAR mappings and one system
		 * thread polling evio + feeding the shared RPC server. */
		if (!sEvrpStarted) {
			win_nt_init();
			sEvHalCtx = *c;
			sEvBars = bars;
			sEvHal = sHal;
			sEvHal.ctx = &sEvHalCtx;
			ev_evio_selftest(&sEvHal, &sEvBars, &r);
			/* ev_evio_selftest shuts the channel down; bring it back for the server. */
			if (evio_channel_init_pci(&sEvHal, &sEvBars) == 0) {
				evio_channel_connect(1);
				for (int i = 0; i < 2000; i++) {
					evio_channel_poll();
					if (evio_channel_state() == 2)
						break;
					h_delay_us(c, 1000);
				}
			}
			if (evio_channel_state() == 2 &&
			    virtio_rpc_init(&sEvrpOps, (const uint8_t *)"windows",
				(const uint8_t *)"fileos-windows-1") == 0) {
				HANDLE th = NULL;
				sEvioRpc = 1;
				if (NT_SUCCESS(PsCreateSystemThread(&th, THREAD_ALL_ACCESS, NULL,
					NULL, NULL, ev_rpc_thread, NULL))) {
					ZwClose(th);
					sEvrpStarted = 1;
					sEvKeepBars = 1;
					ev_report("rpc server running on evio-channel\n");
				} else {
					sEvioRpc = 0;
				}
				int32_t crc = evio_ctrl_init(w_ctrl_set_display, w_ctrl_get_display);
				evio_ctrl_set_hotplug(w_ctrl_volume, w_ctrl_port);
				ev_report("evio-ctrl: init=%d negotiated=%d caps=%x\n",
				    (int)crc, (int)evio_ctrl_negotiated(), (unsigned)evio_ctrl_caps());
			}
		}
	} else if (type == 43) {
		struct EvEvioTest r;
		ev_evio_selftest(&sHal, &bars, &r);
		ev_report("evio-shmem id=%04x base=%llx size=%llu notify=%d -> EVIO_SHMEM_TEST %s\n",
			(unsigned)did, (unsigned long long)r.shm_base, (unsigned long long)r.shm_size,
			(int)r.shm_notify_rc, r.shm_pass ? "PASS" : "FAIL");
		/* Map the shared window and attach/initialise the frozen v1 header. */
		if (r.shm_base && r.shm_size >= 4096) {
			PHYSICAL_ADDRESS pa;
			void *wb;
			pa.QuadPart = (LONGLONG)r.shm_base;
			wb = MmMapIoSpace(pa, (SIZE_T)r.shm_size, MmCached);
			if (wb) {
				int32_t wrc = evio_shmem_win_init((uint8_t *)wb, (size_t)r.shm_size, 256, 0, 0);
				ev_report("evio-shmem win: map=%p init=%d\n", wb, (int)wrc);
			} else {
				ev_report("evio-shmem win: map failed\n");
			}
		}
	}
	if (!sEvKeepBars)
		unmap_bars(c);
}


/* Write a short UTF-8/ASCII diagnostic line to C:\evcore-diag.txt (best effort). */
static void ev_diag(const char *msg)
{
	UNICODE_STRING path;
	OBJECT_ATTRIBUTES oa;
	IO_STATUS_BLOCK iosb;
	HANDLE h = NULL;
	LARGE_INTEGER off;
	NTSTATUS st;

	RtlInitUnicodeString(&path, L"\\??\\C:\\evcore-diag.txt");
	InitializeObjectAttributes(&oa, &path, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE,
		NULL, NULL);
	st = ZwCreateFile(&h, FILE_WRITE_DATA | SYNCHRONIZE, &oa, &iosb, NULL,
		FILE_ATTRIBUTE_NORMAL, FILE_SHARE_READ | FILE_SHARE_WRITE,
		FILE_OPEN_IF, FILE_SYNCHRONOUS_IO_NONALERT, NULL, 0);
	if (!NT_SUCCESS(st))
		return;
	off.QuadPart = 0;
	st = ZwWriteFile(h, NULL, NULL, NULL, &iosb, (PVOID)msg, (ULONG)strlen(msg), &off, NULL);
	ZwClose(h);
	(void)st;
}

/* Read the PCI IDs of bus/dev/fn0..7 and start EVRP on the evio-channel function
 * (1af4:106a) without running the other self-tests first. */
static int ev_try_evio_rpc(void);
static int ev_try_evio_rpc(void)
{
	struct HalCtx c;
	for (ULONG dev = 0; dev < 32; dev++) {
		for (ULONG fn = 0; fn < 8; fn++) {
			PCI_SLOT_NUMBER slot;
			u32 id = 0;
			u16 ven, did;
			slot.u.AsULONG = 0;
			slot.u.bits.DeviceNumber = dev;
			slot.u.bits.FunctionNumber = fn;
			memset(&c, 0, sizeof(c));
			c.bus = 0;
			c.slot = slot.u.AsULONG;
			if (pci_read_bytes(&c, 0, 4, &id) < 4)
				continue;
			ven = (u16)(id & 0xffff);
			did = (u16)(id >> 16);
			if (ven == 0x1af4 && did == 0x106a) {
				struct BarMap bars;
				struct EvEvioTest r;
				memset(&bars, 0, sizeof(bars));
				map_bars(&c, &bars);
				sEvHalCtx = c;
				sEvBars = bars;
				sEvHal = sHal;
				sEvHal.ctx = &sEvHalCtx;
				ev_evio_selftest(&sEvHal, &sEvBars, &r);
				if (evio_channel_init_pci(&sEvHal, &sEvBars) == 0) {
					evio_channel_connect(1);
					for (int i = 0; i < 2000; i++) {
						evio_channel_poll();
						if (evio_channel_state() == 2)
							break;
						h_delay_us(&c, 1000);
					}
				}
				if (evio_channel_state() == 2 &&
				    virtio_rpc_init(&sEvrpOps, (const uint8_t *)"windows",
					(const uint8_t *)"fileos-windows-1") == 0) {
					HANDLE th = NULL;
					NTSTATUS tst;
					sEvioRpc = 1;
					/* Negotiate the evio control plane BEFORE starting the RPC poll
					 * thread: evio_ctrl_init() polls the channel itself and the Rust
					 * core state is not reentrant. */
					int32_t crc = -1;
					for (int attempt = 0; attempt < 10 && crc != 0; attempt++) {
						if (attempt > 0) {
							/* Re-open the control channel before retrying: a failed
							 * attempt leaves the state machine with CONNECT sent. */
							evio_channel_connect(1);
							for (int i = 0; i < 200; i++) {
								evio_channel_poll();
								if (evio_channel_state() == 2)
									break;
								h_delay_us(&c, 1000);
							}
						}
						crc = evio_ctrl_init(w_ctrl_set_display, w_ctrl_get_display);
					}
					evio_ctrl_set_hotplug(w_ctrl_volume, w_ctrl_port);
					ev_report("evio-ctrl: init=%d negotiated=%d caps=%x\n",
					    (int)crc, (int)evio_ctrl_negotiated(), (unsigned)evio_ctrl_caps());
					tst = PsCreateSystemThread(&th, THREAD_ALL_ACCESS, NULL,
						NULL, NULL, ev_rpc_thread, NULL);
					if (NT_SUCCESS(tst)) {
						ZwClose(th);
						sEvrpStarted = 1;
						sEvKeepBars = 1;
						ev_diag("EVRP_OVER_EVIO started\n");
						ev_report("rpc server running on evio-channel\n");
						return 1;
					}
					sEvioRpc = 0;
				}
				ev_diag("EVRP_OVER_EVIO failed\n");
				return 0;
			}
		}
	}
	return 0;
}

static void run_all(void);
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
				if (ven != 0x1af4 || (did < 0x1040 && did != 0x1000) || did > 0x107f) {
					if (fn == 0)
						break; /* no multi-function device */
					continue;
				}
				/* The evio-channel/evio-shmem functions are already owned by the
				 * EVRP server thread (ev_try_evio_rpc); do not re-probe them. */
				if (sEvrpStarted && did == 0x106a)
					continue; /* evio-channel owned by the EVRP thread */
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
	ev_exec_destroy_device();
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
			if (ven != 0x1af4 || (did < 0x1040 && did != 0x1000) || did > 0x107f)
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
	ev_diag("DriverEntry\n");
	ev_exec_create_device(DriverObject);
	/* EVRP over evio-channel is the primary control channel: bring it up first so the
	 * host can drive the guest even if one of the other self-tests stalls. */
	{
		struct HalCtx c;
		memset(&c, 0, sizeof(c));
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
		if (ev_try_evio_rpc()) {
			/* EVRP is up on evio-channel; also drive the remaining virtio
			 * functions so native drivers (rng, balloon, input, ...) register. */
			ev_diag("DriverEntry evrp started; running native devices\n");
			run_all();
			(void)ev_write_report();
			ev_com1_write("EVCORE_REPORT_END\r\n", 19);
			if (ev_is_reactos())
				ev_rpc_poll_forever();
			return STATUS_SUCCESS;
		}
	}
	ev_diag("falling back to run_all\n");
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
