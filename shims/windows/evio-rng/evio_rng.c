/* evio_rng.c - Windows WDM function driver for the virtio-rng PCI function
 * (1af4:1044 modern, 0x1040 + VIRTIO_ID_RNG=4), driving the shared Rust
 * virtio-rng core (virtio_rng_* C ABI).
 *
 * The driver is a normal PnP function driver: AddDevice attaches an FDO to the
 * PCI PDO, IRP_MN_START_DEVICE maps the BARs and initialises the core, and a
 * control device \Device\EvioRng (\DosDevices\EvioRng) serves read requests
 * with random bytes from virtio_rng_read_inst(0, ).
 */
#include <ntddk.h>
#include <stdint.h>
#include <stddef.h>

#include "evcore_abi.h"

#define EVIO_RNG_TAG 'gnRE'
#define EVIO_RNG_REPORT_PATH L"\\??\\C:\\evio-rng-report.txt"

typedef struct _EVIO_RNG_DEVEXT {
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
    volatile LONG reads;
    volatile LONG bytes;
} EVIO_RNG_DEVEXT, *PEVIO_RNG_DEVEXT;

static PDEVICE_OBJECT g_Fdo;
static PEVIO_RNG_DEVEXT g_Ext;
static FAST_MUTEX g_read_lock;
static char g_report[2048];
static size_t g_report_len;

static void ev_rng_report(const char *s)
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

static void ev_rng_report_flush(void)
{
    UNICODE_STRING up;
    OBJECT_ATTRIBUTES oa;
    IO_STATUS_BLOCK iosb;
    HANDLE h = NULL;
    LARGE_INTEGER off;

    RtlInitUnicodeString(&up, EVIO_RNG_REPORT_PATH);
    InitializeObjectAttributes(&oa, &up, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, NULL);
    if (!NT_SUCCESS(ZwCreateFile(&h, FILE_WRITE_DATA | SYNCHRONIZE, &oa, &iosb, NULL,
            FILE_ATTRIBUTE_NORMAL, FILE_SHARE_READ | FILE_SHARE_WRITE,
            FILE_OVERWRITE_IF, FILE_SYNCHRONOUS_IO_NONALERT | FILE_NON_DIRECTORY_FILE, NULL, 0)))
        return;
    off.QuadPart = 0;
    ZwWriteFile(h, NULL, NULL, NULL, &iosb, g_report, (ULONG)g_report_len, &off, NULL);
    ZwClose(h);
}

static void ev_rng_report_num(const char *key, unsigned long v)
{
    char b[96];
    int i = 0;
    while (*key && i < 60) b[i++] = *key++;
    b[i++] = '=';
    b[i++] = '0'; b[i++] = 'x';
    for (int s = 28; s >= 0; s -= 4)
        b[i++] = "0123456789abcdef"[(v >> s) & 0xf];
    b[i] = 0;
    ev_rng_report(b);
}

/* ---- HalTable glue ---- */

static uint8_t h_mmio_read8(void *ctx, size_t a) { (void)ctx; return *(volatile uint8_t *)a; }
static void h_mmio_write8(void *ctx, size_t a, uint8_t v) { (void)ctx; *(volatile uint8_t *)a = v; }
static uint16_t h_mmio_read16(void *ctx, size_t a) { (void)ctx; return *(volatile uint16_t *)a; }
static void h_mmio_write16(void *ctx, size_t a, uint16_t v) { (void)ctx; *(volatile uint16_t *)a = v; }
static uint32_t h_mmio_read32(void *ctx, size_t a) { (void)ctx; return *(volatile uint32_t *)a; }
static void h_mmio_write32(void *ctx, size_t a, uint32_t v) { (void)ctx; *(volatile uint32_t *)a = v; }

static void ev_rng_cfg_refresh(PEVIO_RNG_DEVEXT d)
{
    ULONG got = HalGetBusDataByOffset(PCIConfiguration, d->Bus, d->Slot, d->cfg, 0, 256);
    if (got < 256)
        RtlZeroMemory(d->cfg + got, 256 - got);
}

static uint32_t h_pci_read_config(void *ctx, uint16_t off, uint8_t len)
{
    PEVIO_RNG_DEVEXT d = (PEVIO_RNG_DEVEXT)ctx;
    uint32_t val = 0;
    if (len > 4) len = 4;
    if (off + len > 256) return 0;
    ev_rng_cfg_refresh(d);
    RtlCopyMemory(&val, &d->cfg[off], len);
    return val;
}

static void h_pci_write_config(void *ctx, uint16_t off, uint8_t len, uint32_t val)
{
    PEVIO_RNG_DEVEXT d = (PEVIO_RNG_DEVEXT)ctx;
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

static void ev_rng_map_bars(PEVIO_RNG_DEVEXT d)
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

        ev_rng_cfg_refresh(d);
        RtlCopyMemory(&lo, &d->cfg[0x10 + i * 4], 4);
        if (lo == 0 || lo == 0xffffffffu)
            continue;
        if (lo & 1)
            continue; /* I/O BAR */
        type = (UCHAR)((lo >> 1) & 3);
        if (type == 1)
            continue;
        is64 = (type == 2);
        base = (uint64_t)(lo & ~0xfu);
        if (is64 && i < 5) {
            RtlCopyMemory(&hi, &d->cfg[0x14 + i * 4], 4);
            base |= ((uint64_t)hi << 32);
        }
        /* VirtioPci generic: BAR0 modern windows 0x4000, BAR1 MSI-X 0x2000. */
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

static void ev_rng_unmap_bars(PEVIO_RNG_DEVEXT d)
{
    int i;
    for (i = 0; i < 6; i++) {
        if (d->bars[i]) {
            MmUnmapIoSpace(d->bars[i], d->bar_sizes[i]);
            d->bars[i] = NULL;
        }
    }
}

static NTSTATUS ev_rng_hw_start(PEVIO_RNG_DEVEXT d)
{
    uint16_t cmd = 0;
    int32_t rc;

    ev_rng_map_bars(d);
    ev_rng_cfg_refresh(d);
    RtlCopyMemory(&cmd, &d->cfg[4], 2);
    cmd |= 0x2; /* memory space */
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

    rc = virtio_rng_init_pci_inst(0, &d->hal, &d->barmap);
    ev_rng_report_num("init_rc", (unsigned long)rc);
    if (rc != 0)
        return STATUS_UNSUCCESSFUL;
    d->HwReady = TRUE;
    return STATUS_SUCCESS;
}

static void ev_rng_hw_stop(PEVIO_RNG_DEVEXT d)
{
    if (d->HwReady) {
        virtio_rng_shutdown_inst(0);
        d->HwReady = FALSE;
    }
    ev_rng_unmap_bars(d);
}

/* ---- IRP handlers ---- */

static NTSTATUS ev_rng_pnp(PDEVICE_OBJECT fdo, PIRP irp)
{
    PEVIO_RNG_DEVEXT d = (PEVIO_RNG_DEVEXT)fdo->DeviceExtension;
    PIO_STACK_LOCATION sp = IoGetCurrentIrpStackLocation(irp);
    NTSTATUS st = STATUS_SUCCESS;

    switch (sp->MinorFunction) {
    case IRP_MN_START_DEVICE:
        ev_rng_report("START_DEVICE");
        ev_rng_report_num("bus", d->Bus);
        ev_rng_report_num("slot", d->Slot);
        ev_rng_report_num("hw_start", (unsigned long)ev_rng_hw_start(d));
        d->Started = TRUE;
        ev_rng_report_num("feats_lo", (unsigned long)(virtio_rng_features_inst(0) & 0xffffffffULL));
        ev_rng_report_flush();
        IoSkipCurrentIrpStackLocation(irp);
        return IoCallDriver(d->Lower, irp);
    case IRP_MN_STOP_DEVICE:
        if (d->Started) {
            ev_rng_hw_stop(d);
            d->Started = FALSE;
        }
        IoSkipCurrentIrpStackLocation(irp);
        return IoCallDriver(d->Lower, irp);
    case IRP_MN_REMOVE_DEVICE:
        if (d->Started) {
            ev_rng_hw_stop(d);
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

static NTSTATUS ev_rng_power(PDEVICE_OBJECT fdo, PIRP irp)
{
    PEVIO_RNG_DEVEXT d = (PEVIO_RNG_DEVEXT)fdo->DeviceExtension;
    PoStartNextPowerIrp(irp);
    IoSkipCurrentIrpStackLocation(irp);
    return PoCallDriver(d->Lower, irp);
}

static NTSTATUS ev_rng_create(PDEVICE_OBJECT dev, PIRP irp)
{
    (void)dev;
    irp->IoStatus.Status = STATUS_SUCCESS;
    irp->IoStatus.Information = 0;
    IoCompleteRequest(irp, IO_NO_INCREMENT);
    return STATUS_SUCCESS;
}

static NTSTATUS ev_rng_close(PDEVICE_OBJECT dev, PIRP irp)
{
    (void)dev;
    irp->IoStatus.Status = STATUS_SUCCESS;
    irp->IoStatus.Information = 0;
    IoCompleteRequest(irp, IO_NO_INCREMENT);
    return STATUS_SUCCESS;
}

static NTSTATUS ev_rng_read(PDEVICE_OBJECT dev, PIRP irp)
{
    PIO_STACK_LOCATION sp = IoGetCurrentIrpStackLocation(irp);
    PEVIO_RNG_DEVEXT d = g_Ext;
    ULONG len = sp->Parameters.Read.Length;
    PUCHAR buf = (PUCHAR)irp->AssociatedIrp.SystemBuffer;
    ULONG done = 0;
    NTSTATUS st = STATUS_SUCCESS;

    (void)dev;
    if (!d || !d->HwReady) {
        st = STATUS_DEVICE_NOT_READY;
    } else {
        ExAcquireFastMutex(&g_read_lock);
        while (done < len) {
            ULONG chunk = len - done;
            int32_t n;
            if (chunk > 256) chunk = 256;
            n = virtio_rng_read_inst(0, buf + done, chunk);
            if (n <= 0) {
                if (done == 0) st = STATUS_UNSUCCESSFUL;
                break;
            }
            done += (ULONG)n;
        }
        ExReleaseFastMutex(&g_read_lock);
        if (done > 0) {
            InterlockedIncrement(&d->reads);
            InterlockedAdd(&d->bytes, (LONG)done);
        }
    }
    irp->IoStatus.Status = st;
    irp->IoStatus.Information = (st == STATUS_SUCCESS) ? done : 0;
    IoCompleteRequest(irp, IO_NO_INCREMENT);
    return st;
}

static NTSTATUS ev_rng_ioctl(PDEVICE_OBJECT dev, PIRP irp)
{
    PIO_STACK_LOCATION sp = IoGetCurrentIrpStackLocation(irp);
    PEVIO_RNG_DEVEXT d = g_Ext;
    ULONG code = sp->Parameters.DeviceIoControl.IoControlCode;
    ULONG outlen = sp->Parameters.DeviceIoControl.OutputBufferLength;
    ULONG *out = (ULONG *)irp->AssociatedIrp.SystemBuffer;
    NTSTATUS st = STATUS_SUCCESS;

    (void)dev;
    switch (code) {
    case CTL_CODE(FILE_DEVICE_UNKNOWN, 0x800, METHOD_BUFFERED, FILE_READ_ACCESS):
        /* Query: 4 ULONGs { ready, reads, bytes, features_lo } */
        if (outlen < 16) {
            st = STATUS_BUFFER_TOO_SMALL;
            break;
        }
        out[0] = (d && d->HwReady) ? 1 : 0;
        out[1] = d ? (ULONG)d->reads : 0;
        out[2] = d ? (ULONG)d->bytes : 0;
        out[3] = d ? (ULONG)(virtio_rng_features_inst(0) & 0xffffffffULL) : 0;
        irp->IoStatus.Information = 16;
        break;
    default:
        st = STATUS_INVALID_DEVICE_REQUEST;
        break;
    }
    irp->IoStatus.Status = st;
    IoCompleteRequest(irp, IO_NO_INCREMENT);
    return st;
}

static NTSTATUS ev_rng_add_device(PDRIVER_OBJECT drv, PDEVICE_OBJECT pdo)
{
    PDEVICE_OBJECT fdo = NULL;
    PEVIO_RNG_DEVEXT d;
    NTSTATUS st;
    ULONG bus = 0, addr = 0, len = 0;

    st = IoCreateDevice(drv, sizeof(EVIO_RNG_DEVEXT), NULL, FILE_DEVICE_UNKNOWN,
                        FILE_DEVICE_SECURE_OPEN, FALSE, &fdo);
    if (!NT_SUCCESS(st))
        return st;
    d = (PEVIO_RNG_DEVEXT)fdo->DeviceExtension;
    RtlZeroMemory(d, sizeof(*d));
    d->Fdo = fdo;
    d->Pdo = pdo;

    st = IoGetDeviceProperty(pdo, DevicePropertyBusNumber, sizeof(bus), &bus, &len);
    if (!NT_SUCCESS(st)) bus = 0;
    st = IoGetDeviceProperty(pdo, DevicePropertyAddress, sizeof(addr), &addr, &len);
    if (!NT_SUCCESS(st)) addr = 0;
    d->Bus = bus;
    /* For PCI, DevicePropertyAddress is (DeviceNumber << 16) | FunctionNumber. */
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
    ev_rng_report("ADD_DEVICE");
    ev_rng_report_num("bus", d->Bus);
    ev_rng_report_num("slot", d->Slot);
    ev_rng_report_num("addr", addr);
    return STATUS_SUCCESS;
}

static VOID ev_rng_unload(PDRIVER_OBJECT drv)
{
    (void)drv;
}

NTSTATUS DriverEntry(PDRIVER_OBJECT drv, PUNICODE_STRING regpath)
{
    PDEVICE_OBJECT ctl = NULL;
    ev_rng_report("DriverEntry enter");
    ExInitializeFastMutex(&g_read_lock);
    UNICODE_STRING devname, symname;
    NTSTATUS st;
    int i;

    (void)regpath;
    for (i = 0; i < IRP_MJ_MAXIMUM_FUNCTION; i++)
        drv->MajorFunction[i] = NULL;
    drv->DriverUnload = ev_rng_unload;
    drv->DriverExtension->AddDevice = ev_rng_add_device;
    drv->MajorFunction[IRP_MJ_CREATE] = ev_rng_create;
    drv->MajorFunction[IRP_MJ_CLOSE] = ev_rng_close;
    drv->MajorFunction[IRP_MJ_CLEANUP] = ev_rng_close;
    drv->MajorFunction[IRP_MJ_READ] = ev_rng_read;
    drv->MajorFunction[IRP_MJ_DEVICE_CONTROL] = ev_rng_ioctl;
    drv->MajorFunction[IRP_MJ_PNP] = ev_rng_pnp;
    drv->MajorFunction[IRP_MJ_POWER] = ev_rng_power;

    RtlInitUnicodeString(&devname, L"\\Device\\EvioRng");
    st = IoCreateDevice(drv, 0, &devname, FILE_DEVICE_UNKNOWN, FILE_DEVICE_SECURE_OPEN, FALSE, &ctl);
    if (!NT_SUCCESS(st))
        return st;
    ctl->Flags |= DO_BUFFERED_IO;
    RtlInitUnicodeString(&symname, L"\\DosDevices\\EvioRng");
    st = IoCreateSymbolicLink(&symname, &devname);
    if (!NT_SUCCESS(st)) {
        IoDeleteDevice(ctl);
        return st;
    }
    ev_rng_report("DriverEntry");
    ev_rng_report_flush();
    return STATUS_SUCCESS;
}
