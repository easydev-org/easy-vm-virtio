/* evio_snd.c - Windows WDM function driver for the virtio-snd PCI function
 * (1af4:1059 modern, 0x1040 + VIRTIO_ID_SND=25), driving the shared Rust
 * virtio-snd core (virtio_snd_* C ABI).
 *
 * AddDevice attaches an FDO to the PCI PDO; IRP_MN_START_DEVICE maps BAR0
 * (modern 0x4000) / BAR1 (MSI-X 0x2000) and calls virtio_snd_init_pci. The
 * control device \Device\EvioSnd (\DosDevices\EvioSnd) serves:
 *   IOCTL 0x00222000  query: {ready, streams, jacks, chmaps, controls, feats_lo}
 *   IOCTL 0x00222004  play silence: in = {stream_id, frames}, out = {rc}
 *   IOCTL 0x00222008  pcm info: in = {stream_id}, out = {direction, features,
 *                     formats, rates, chmin, chmax}
 *   IOCTL 0x0022200c  setup+start+play+stop+release self-test: out = {rc}
 */
#include <ntddk.h>
#include <stdint.h>
#include <stddef.h>

#include "evcore_abi.h"

#define EVIO_SND_TAG 'dnSE'
#define EVIO_SND_REPORT_PATH L"\\??\\C:\\evio-snd-report.txt"

#define IOCTL_EVIO_SND_QUERY   CTL_CODE(FILE_DEVICE_UNKNOWN, 0x800, METHOD_BUFFERED, FILE_READ_ACCESS)
#define IOCTL_EVIO_SND_PLAY    CTL_CODE(FILE_DEVICE_UNKNOWN, 0x801, METHOD_BUFFERED, FILE_READ_ACCESS)
#define IOCTL_EVIO_SND_PCMINFO CTL_CODE(FILE_DEVICE_UNKNOWN, 0x802, METHOD_BUFFERED, FILE_READ_ACCESS)
#define IOCTL_EVIO_SND_SELFTEST CTL_CODE(FILE_DEVICE_UNKNOWN, 0x803, METHOD_BUFFERED, FILE_READ_ACCESS)

typedef struct _EVIO_SND_DEVEXT {
    PDEVICE_OBJECT Fdo;
    PDEVICE_OBJECT Lower;
    PDEVICE_OBJECT Pdo;
    ULONG Bus;
    ULONG Slot;
    BOOLEAN Started;
    BOOLEAN HwReady;
    void *bars[6];
    ULONG bar_sizes[6];
    struct BarMap barmap;
    struct HalTable hal;
    UCHAR cfg[256];
    volatile LONG calls;
} EVIO_SND_DEVEXT, *PEVIO_SND_DEVEXT;

static PDEVICE_OBJECT g_Fdo;
static PEVIO_SND_DEVEXT g_Ext;
static FAST_MUTEX g_snd_lock;
static char g_report[2048];
static size_t g_report_len;

static void ev_snd_report(const char *s)
{
    size_t n = 0;
    while (s[n] && g_report_len + n + 2 < sizeof(g_report))
        n++;
    for (size_t i = 0; i < n; i++)
        g_report[g_report_len + i] = s[i];
    g_report_len += n;
    g_report[g_report_len++] = '\r';
    g_report[g_report_len++] = '\n';
    g_report[g_report_len] = 0;
}

static void ev_snd_report_num(const char *key, unsigned long v)
{
    char b[96];
    int i = 0;
    while (*key && i < 60) b[i++] = *key++;
    b[i++] = '=';
    b[i++] = '0'; b[i++] = 'x';
    for (int s = 28; s >= 0; s -= 4)
        b[i++] = "0123456789abcdef"[(v >> s) & 0xf];
    b[i] = 0;
    ev_snd_report(b);
}

static void ev_snd_report_flush(void)
{
    UNICODE_STRING up;
    OBJECT_ATTRIBUTES oa;
    IO_STATUS_BLOCK iosb;
    HANDLE h = NULL;
    LARGE_INTEGER off;

    RtlInitUnicodeString(&up, EVIO_SND_REPORT_PATH);
    InitializeObjectAttributes(&oa, &up, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, NULL);
    if (!NT_SUCCESS(ZwCreateFile(&h, FILE_WRITE_DATA | SYNCHRONIZE, &oa, &iosb, NULL,
            FILE_ATTRIBUTE_NORMAL, FILE_SHARE_READ | FILE_SHARE_WRITE,
            FILE_OVERWRITE_IF, FILE_SYNCHRONOUS_IO_NONALERT | FILE_NON_DIRECTORY_FILE, NULL, 0)))
        return;
    off.QuadPart = 0;
    ZwWriteFile(h, NULL, NULL, NULL, &iosb, g_report, (ULONG)g_report_len, &off, NULL);
    ZwClose(h);
}

/* ---- HalTable glue ---- */

static uint8_t h_mmio_read8(void *ctx, size_t a) { (void)ctx; return *(volatile uint8_t *)a; }
static void h_mmio_write8(void *ctx, size_t a, uint8_t v) { (void)ctx; *(volatile uint8_t *)a = v; }
static uint16_t h_mmio_read16(void *ctx, size_t a) { (void)ctx; return *(volatile uint16_t *)a; }
static void h_mmio_write16(void *ctx, size_t a, uint16_t v) { (void)ctx; *(volatile uint16_t *)a = v; }
static uint32_t h_mmio_read32(void *ctx, size_t a) { (void)ctx; return *(volatile uint32_t *)a; }
static void h_mmio_write32(void *ctx, size_t a, uint32_t v) { (void)ctx; *(volatile uint32_t *)a = v; }

static void ev_snd_cfg_refresh(PEVIO_SND_DEVEXT d)
{
    ULONG got = HalGetBusDataByOffset(PCIConfiguration, d->Bus, d->Slot, d->cfg, 0, 256);
    if (got < 256)
        RtlZeroMemory(d->cfg + got, 256 - got);
}

static uint32_t h_pci_read_config(void *ctx, uint16_t off, uint8_t len)
{
    PEVIO_SND_DEVEXT d = (PEVIO_SND_DEVEXT)ctx;
    uint32_t val = 0;
    if (len > 4) len = 4;
    if (off + len > 256) return 0;
    ev_snd_cfg_refresh(d);
    RtlCopyMemory(&val, &d->cfg[off], len);
    return val;
}

static void h_pci_write_config(void *ctx, uint16_t off, uint8_t len, uint32_t val)
{
    PEVIO_SND_DEVEXT d = (PEVIO_SND_DEVEXT)ctx;
    if (len > 4) len = 4;
    HalSetBusDataByOffset(PCIConfiguration, d->Bus, d->Slot, &val, off, len);
}

static int h_dma_alloc(void *ctx, size_t len, size_t align, struct DmaBuf *out)
{
    PHYSICAL_ADDRESS hi, pa;
    size_t size;
    void *virt;
    (void)ctx; (void)align;
    if (len == 0) return 0;
    size = (len + PAGE_SIZE - 1) & ~(size_t)(PAGE_SIZE - 1);
    hi.QuadPart = 0xFFFFFFFFULL;
    virt = MmAllocateContiguousMemory(size, hi);
    if (virt == NULL) return 0;
    RtlZeroMemory(virt, size);
    pa = MmGetPhysicalAddress(virt);
    if (pa.QuadPart == 0) { MmFreeContiguousMemory(virt); return 0; }
    out->virt = (uint8_t *)virt;
    out->dma = (uint64_t)pa.QuadPart;
    out->len = size;
    return 1;
}

static void h_dma_free(void *ctx, const struct DmaBuf *b)
{
    (void)ctx;
    if (b && b->virt) MmFreeContiguousMemory(b->virt);
}

static void h_dma_sync(void *ctx, const struct DmaBuf *b) { (void)ctx; (void)b; }

static uint64_t h_now_us(void *ctx)
{
    LARGE_INTEGER c;
    (void)ctx;
    KeQueryPerformanceCounter(&c);
    return (uint64_t)c.QuadPart / 10;
}

static void h_delay_us(void *ctx, uint32_t us) { (void)ctx; KeStallExecutionProcessor(us); }
static size_t h_page_size(void *ctx) { (void)ctx; return PAGE_SIZE; }
static void h_log(void *ctx, uint8_t level, const uint8_t *msg, size_t len)
{
    (void)ctx; (void)level; (void)msg; (void)len;
}

static void ev_snd_map_bars(PEVIO_SND_DEVEXT d)
{
    int i;
    RtlZeroMemory(&d->barmap, sizeof(d->barmap));
    for (i = 0; i < 6; i++) {
        uint32_t lo = 0, hi = 0;
        uint64_t base, size;
        UCHAR type;
        int is64;
        PHYSICAL_ADDRESS pa;
        PVOID va;

        ev_snd_cfg_refresh(d);
        RtlCopyMemory(&lo, &d->cfg[0x10 + i * 4], 4);
        if (lo == 0 || lo == 0xffffffffu)
            continue;
        if (lo & 1)
            continue;
        type = (UCHAR)((lo >> 1) & 3);
        if (type == 1)
            continue;
        is64 = (type == 2);
        base = (uint64_t)(lo & ~0xfu);
        if (is64 && i < 5) {
            RtlCopyMemory(&hi, &d->cfg[0x14 + i * 4], 4);
            base |= ((uint64_t)hi << 32);
        }
        size = (i == 0) ? 0x4000 : ((i == 1) ? 0x2000 : 0x1000);
        if (base == 0)
            continue;
        pa.QuadPart = (LONGLONG)base;
        va = MmMapIoSpace(pa, (SIZE_T)size, MmNonCached);
        if (!va)
            continue;
        d->bars[i] = va;
        d->bar_sizes[i] = (ULONG)size;
        d->barmap.bases[i] = (size_t)va;
        if (is64 && i < 5) {
            d->bars[i + 1] = va;
            d->bar_sizes[i + 1] = (ULONG)size;
            d->barmap.bases[i + 1] = (size_t)va;
            i++;
        }
    }
}

static void ev_snd_unmap_bars(PEVIO_SND_DEVEXT d)
{
    int i;
    for (i = 0; i < 6; i++) {
        if (d->bars[i]) {
            MmUnmapIoSpace(d->bars[i], d->bar_sizes[i]);
            d->bars[i] = NULL;
        }
    }
}

static NTSTATUS ev_snd_hw_start(PEVIO_SND_DEVEXT d)
{
    uint16_t cmd = 0;
    int32_t rc;

    ev_snd_map_bars(d);
    ev_snd_cfg_refresh(d);
    RtlCopyMemory(&cmd, &d->cfg[4], 2);
    cmd |= 0x2;
    HalSetBusDataByOffset(PCIConfiguration, d->Bus, d->Slot, &cmd, 4, 2);

    RtlZeroMemory(&d->hal, sizeof(d->hal));
    d->hal.ctx = d;
    d->hal.mmio_read8 = h_mmio_read8;
    d->hal.mmio_write8 = h_mmio_write8;
    d->hal.mmio_read16 = h_mmio_read16;
    d->hal.mmio_write16 = h_mmio_write16;
    d->hal.mmio_read32 = h_mmio_read32;
    d->hal.mmio_write32 = h_mmio_write32;
    d->hal.pci_read_config = h_pci_read_config;
    d->hal.pci_write_config = h_pci_write_config;
    d->hal.dma_alloc = h_dma_alloc;
    d->hal.dma_free = h_dma_free;
    d->hal.dma_sync_for_device = h_dma_sync;
    d->hal.dma_sync_for_cpu = h_dma_sync;
    d->hal.now_us = h_now_us;
    d->hal.delay_us = h_delay_us;
    d->hal.page_size = h_page_size;
    d->hal.log = h_log;

    rc = virtio_snd_init_pci_inst(0, &d->hal, &d->barmap);
    ev_snd_report_num("init_rc", (unsigned long)rc);
    if (rc != 0)
        return STATUS_UNSUCCESSFUL;
    d->HwReady = TRUE;
    return STATUS_SUCCESS;
}

static void ev_snd_hw_stop(PEVIO_SND_DEVEXT d)
{
    if (d->HwReady) {
        virtio_snd_shutdown_inst(0);
        d->HwReady = FALSE;
    }
    ev_snd_unmap_bars(d);
}

/* ---- IRP handlers ---- */

static NTSTATUS ev_snd_pnp(PDEVICE_OBJECT fdo, PIRP irp)
{
    PEVIO_SND_DEVEXT d = (PEVIO_SND_DEVEXT)fdo->DeviceExtension;
    PIO_STACK_LOCATION sp = IoGetCurrentIrpStackLocation(irp);
    NTSTATUS st = STATUS_SUCCESS;

    switch (sp->MinorFunction) {
    case IRP_MN_START_DEVICE:
        ev_snd_report("START_DEVICE");
        ev_snd_report_num("bus", d->Bus);
        ev_snd_report_num("slot", d->Slot);
        ev_snd_report_num("hw_start", (unsigned long)ev_snd_hw_start(d));
        d->Started = TRUE;
        {
            uint32_t j = 0, s = 0, c = 0, ctl = 0;
            int32_t rc = d->HwReady ? virtio_snd_counts_inst(0, &j, &s, &c, &ctl) : -1;
            ev_snd_report_num("counts_rc", (unsigned long)rc);
            ev_snd_report_num("jacks", j);
            ev_snd_report_num("streams", s);
            ev_snd_report_num("chmaps", c);
            ev_snd_report_num("controls", ctl);
            ev_snd_report_num("feats_lo", (unsigned long)(virtio_snd_features_inst(0) & 0xffffffffULL));
        }
        ev_snd_report_flush();
        IoSkipCurrentIrpStackLocation(irp);
        return IoCallDriver(d->Lower, irp);
    case IRP_MN_STOP_DEVICE:
        if (d->Started) {
            ev_snd_hw_stop(d);
            d->Started = FALSE;
        }
        IoSkipCurrentIrpStackLocation(irp);
        return IoCallDriver(d->Lower, irp);
    case IRP_MN_REMOVE_DEVICE:
        if (d->Started) {
            ev_snd_hw_stop(d);
            d->Started = FALSE;
        }
        IoSkipCurrentIrpStackLocation(irp);
        st = IoCallDriver(d->Lower, irp);
        IoDetachDevice(d->Lower);
        IoDeleteDevice(fdo);
        if (g_Ext == d) {
            g_Ext = NULL;
            g_Fdo = NULL;
        }
        return st;
    default:
        IoSkipCurrentIrpStackLocation(irp);
        return IoCallDriver(d->Lower, irp);
    }
}

static NTSTATUS ev_snd_power(PDEVICE_OBJECT fdo, PIRP irp)
{
    PEVIO_SND_DEVEXT d = (PEVIO_SND_DEVEXT)fdo->DeviceExtension;
    PoStartNextPowerIrp(irp);
    IoSkipCurrentIrpStackLocation(irp);
    return PoCallDriver(d->Lower, irp);
}

static NTSTATUS ev_snd_create(PDEVICE_OBJECT dev, PIRP irp)
{
    (void)dev;
    irp->IoStatus.Status = STATUS_SUCCESS;
    irp->IoStatus.Information = 0;
    IoCompleteRequest(irp, IO_NO_INCREMENT);
    return STATUS_SUCCESS;
}

static NTSTATUS ev_snd_ioctl(PDEVICE_OBJECT dev, PIRP irp)
{
    PIO_STACK_LOCATION sp = IoGetCurrentIrpStackLocation(irp);
    PEVIO_SND_DEVEXT d = g_Ext;
    ULONG code = sp->Parameters.DeviceIoControl.IoControlCode;
    ULONG inlen = sp->Parameters.DeviceIoControl.InputBufferLength;
    ULONG outlen = sp->Parameters.DeviceIoControl.OutputBufferLength;
    ULONG *buf = (ULONG *)irp->AssociatedIrp.SystemBuffer;
    NTSTATUS st = STATUS_SUCCESS;

    (void)dev;
    if (!d || !d->HwReady) {
        irp->IoStatus.Status = STATUS_DEVICE_NOT_READY;
        IoCompleteRequest(irp, IO_NO_INCREMENT);
        return STATUS_DEVICE_NOT_READY;
    }
    ExAcquireFastMutex(&g_snd_lock);
    switch (code) {
    case IOCTL_EVIO_SND_QUERY: {
        uint32_t j = 0, s = 0, c = 0, ctl = 0;
        if (outlen < 24) { st = STATUS_BUFFER_TOO_SMALL; break; }
        virtio_snd_counts_inst(0, &j, &s, &c, &ctl);
        buf[0] = 1;
        buf[1] = j; buf[2] = s; buf[3] = c; buf[4] = ctl;
        buf[5] = (ULONG)(virtio_snd_features_inst(0) & 0xffffffffULL);
        irp->IoStatus.Information = 24;
        break;
    }
    case IOCTL_EVIO_SND_PCMINFO: {
        uint32_t sid = (inlen >= 4) ? buf[0] : 0;
        uint8_t dir = 0, chmin = 0, chmax = 0;
        uint32_t feats = 0;
        uint64_t formats = 0, rates = 0;
        int32_t rc;
        if (outlen < 36) { st = STATUS_BUFFER_TOO_SMALL; break; }
        rc = virtio_snd_pcm_info_inst(0, sid, &dir, &feats, &formats, &rates, &chmin, &chmax);
        buf[0] = (ULONG)rc;
        buf[1] = dir;
        buf[2] = feats;
        buf[3] = chmin;
        buf[4] = chmax;
        buf[5] = (ULONG)(formats & 0xffffffffULL);
        buf[6] = (ULONG)(formats >> 32);
        buf[7] = (ULONG)(rates & 0xffffffffULL);
        buf[8] = (ULONG)(rates >> 32);
        irp->IoStatus.Information = 36;
        break;
    }
    case IOCTL_EVIO_SND_PLAY: {
        uint32_t sid = (inlen >= 4) ? buf[0] : 0;
        uint32_t frames = (inlen >= 8) ? buf[1] : 256;
        int32_t rc = virtio_snd_play_silence_inst(0, sid, frames);
        if (outlen < 4) { st = STATUS_BUFFER_TOO_SMALL; break; }
        buf[0] = (ULONG)rc;
        irp->IoStatus.Information = 4;
        break;
    }
    case IOCTL_EVIO_SND_SELFTEST: {
        uint32_t j = 0, s = 0, c = 0, ctl = 0, sid = 0;
        uint8_t dir = 0, chmin = 0, chmax = 0;
        uint32_t feats = 0;
        uint64_t formats = 0, rates = 0;
        int32_t rc = 0;
        if (outlen < 20) { st = STATUS_BUFFER_TOO_SMALL; break; }
        if (virtio_snd_counts_inst(0, &j, &s, &c, &ctl) != 0 || s == 0) {
            buf[0] = (ULONG)-1; irp->IoStatus.Information = 4; break;
        }
        for (uint32_t i = 0; i < s; i++) {
            if (virtio_snd_pcm_info_inst(0, i, &dir, &feats, &formats, &rates, &chmin, &chmax) == 0 && dir == 0) {
                sid = i;
                break;
            }
        }
        rc = virtio_snd_pcm_setup_inst(0, sid, 4096, 1024, 2, 5 /*S16*/, 7 /*48000*/);
        buf[0] = (ULONG)rc;
        buf[1] = 0; buf[2] = 0; buf[3] = 0; buf[4] = sid;
        if (rc == 0) {
            buf[1] = (ULONG)virtio_snd_pcm_start_inst(0, sid, 1);
            buf[2] = (ULONG)virtio_snd_play_silence_inst(0, sid, 256);
            buf[3] = (ULONG)virtio_snd_pcm_start_inst(0, sid, 0);
            buf[4] = (ULONG)virtio_snd_pcm_release_inst(0, sid);
        }
        irp->IoStatus.Information = 20;
        break;
    }
    default:
        st = STATUS_INVALID_DEVICE_REQUEST;
        break;
    }
    ExReleaseFastMutex(&g_snd_lock);
    if (st == STATUS_SUCCESS)
        InterlockedIncrement(&d->calls);
    irp->IoStatus.Status = st;
    IoCompleteRequest(irp, IO_NO_INCREMENT);
    return st;
}

static NTSTATUS ev_snd_add_device(PDRIVER_OBJECT drv, PDEVICE_OBJECT pdo)
{
    PDEVICE_OBJECT fdo = NULL;
    PEVIO_SND_DEVEXT d;
    NTSTATUS st;
    ULONG bus = 0, addr = 0, len = 0;

    st = IoCreateDevice(drv, sizeof(EVIO_SND_DEVEXT), NULL, FILE_DEVICE_UNKNOWN,
                        FILE_DEVICE_SECURE_OPEN, FALSE, &fdo);
    if (!NT_SUCCESS(st))
        return st;
    d = (PEVIO_SND_DEVEXT)fdo->DeviceExtension;
    RtlZeroMemory(d, sizeof(*d));
    d->Fdo = fdo;
    d->Pdo = pdo;

    st = IoGetDeviceProperty(pdo, DevicePropertyBusNumber, sizeof(bus), &bus, &len);
    if (!NT_SUCCESS(st)) bus = 0;
    st = IoGetDeviceProperty(pdo, DevicePropertyAddress, sizeof(addr), &addr, &len);
    if (!NT_SUCCESS(st)) addr = 0;
    d->Bus = bus;
    {
        PCI_SLOT_NUMBER s;
        s.u.AsULONG = 0;
        s.u.bits.DeviceNumber = (addr >> 16) & 0x1f;
        s.u.bits.FunctionNumber = addr & 0x7;
        d->Slot = s.u.AsULONG;
    }

    fdo->Flags |= DO_POWER_PAGABLE | DO_BUFFERED_IO;
    fdo->Flags &= ~DO_DEVICE_INITIALIZING;
    d->Lower = IoAttachDeviceToDeviceStack(fdo, pdo);
    if (!d->Lower) {
        IoDeleteDevice(fdo);
        return STATUS_UNSUCCESSFUL;
    }
    g_Fdo = fdo;
    g_Ext = d;
    ev_snd_report("ADD_DEVICE");
    ev_snd_report_num("bus", d->Bus);
    ev_snd_report_num("slot", d->Slot);
    return STATUS_SUCCESS;
}

static VOID ev_snd_unload(PDRIVER_OBJECT drv)
{
    (void)drv;
}

NTSTATUS DriverEntry(PDRIVER_OBJECT drv, PUNICODE_STRING regpath)
{
    PDEVICE_OBJECT ctl = NULL;
    UNICODE_STRING devname, symname;
    NTSTATUS st;
    int i;

    (void)regpath;
    ExInitializeFastMutex(&g_snd_lock);
    ev_snd_report("DriverEntry enter");
    for (i = 0; i < IRP_MJ_MAXIMUM_FUNCTION; i++)
        drv->MajorFunction[i] = NULL;
    drv->DriverUnload = ev_snd_unload;
    drv->DriverExtension->AddDevice = ev_snd_add_device;
    drv->MajorFunction[IRP_MJ_CREATE] = ev_snd_create;
    drv->MajorFunction[IRP_MJ_CLOSE] = ev_snd_create;
    drv->MajorFunction[IRP_MJ_CLEANUP] = ev_snd_create;
    drv->MajorFunction[IRP_MJ_DEVICE_CONTROL] = ev_snd_ioctl;
    drv->MajorFunction[IRP_MJ_PNP] = ev_snd_pnp;
    drv->MajorFunction[IRP_MJ_POWER] = ev_snd_power;

    RtlInitUnicodeString(&devname, L"\\Device\\EvioSnd");
    st = IoCreateDevice(drv, 0, &devname, FILE_DEVICE_UNKNOWN, FILE_DEVICE_SECURE_OPEN, FALSE, &ctl);
    if (!NT_SUCCESS(st))
        return st;
    ctl->Flags |= DO_BUFFERED_IO;
    RtlInitUnicodeString(&symname, L"\\DosDevices\\EvioSnd");
    st = IoCreateSymbolicLink(&symname, &devname);
    if (!NT_SUCCESS(st)) {
        IoDeleteDevice(ctl);
        return st;
    }
    ev_snd_report("DriverEntry");
    ev_snd_report_flush();
    return STATUS_SUCCESS;
}
