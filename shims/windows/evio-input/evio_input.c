/* evio_input.c - Windows WDM function driver for the virtio-input PCI function
 * (1af4:1052 modern, 0x1040 + VIRTIO_ID_INPUT=18), driving the shared Rust
 * virtio-input core (virtio_input_* C ABI).
 *
 * AddDevice attaches an FDO to the PCI PDO; IRP_MN_START_DEVICE maps BAR0
 * (modern 0x4000) / BAR1 (MSI-X 0x2000) and calls virtio_input_init_pci.
 * The control device \Device\EvioInput (\DosDevices\EvioInput) serves:
 *   IOCTL 0x00222000  query: {ready, feats_lo, feats_hi, has_key, name[64]}
 *   IOCTL 0x00222004  read event: out = {rc, type, code, value}
 *   IOCTL 0x00222008  wait event: in = {timeout_us}, out = {rc, type, code, value}
 *   IOCTL 0x0022200c  evbits: in = {ev_type}, out = {rc, bitmap[128]}
 */
#include <ntddk.h>
#include <stdint.h>
#include <stddef.h>

#include "evcore_abi.h"

#define EVIO_INPUT_TAG 'puIE'
#define EVIO_INPUT_REPORT_PATH L"\\??\\C:\\evio-input-report.txt"

#define IOCTL_EVIO_INPUT_QUERY  CTL_CODE(FILE_DEVICE_UNKNOWN, 0x800, METHOD_BUFFERED, FILE_READ_ACCESS)
#define IOCTL_EVIO_INPUT_READ   CTL_CODE(FILE_DEVICE_UNKNOWN, 0x801, METHOD_BUFFERED, FILE_READ_ACCESS)
#define IOCTL_EVIO_INPUT_WAIT   CTL_CODE(FILE_DEVICE_UNKNOWN, 0x802, METHOD_BUFFERED, FILE_READ_ACCESS)
#define IOCTL_EVIO_INPUT_EVBITS CTL_CODE(FILE_DEVICE_UNKNOWN, 0x803, METHOD_BUFFERED, FILE_READ_ACCESS)

typedef struct _EVIO_INPUT_DEVEXT {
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
    int32_t inst;
} EVIO_INPUT_DEVEXT, *PEVIO_INPUT_DEVEXT;

static PDEVICE_OBJECT g_Fdo;
static PEVIO_INPUT_DEVEXT g_Ext;
static FAST_MUTEX g_input_lock;
static char g_report[2048];
static size_t g_report_len;

static void ev_i_report(const char *s)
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

static void ev_i_report_num(const char *key, unsigned long v)
{
    char b[96];
    int i = 0;
    while (*key && i < 60) b[i++] = *key++;
    b[i++] = '=';
    b[i++] = '0'; b[i++] = 'x';
    for (int s = 28; s >= 0; s -= 4)
        b[i++] = "0123456789abcdef"[(v >> s) & 0xf];
    b[i] = 0;
    ev_i_report(b);
}

static void ev_i_report_flush(void)
{
    UNICODE_STRING up;
    OBJECT_ATTRIBUTES oa;
    IO_STATUS_BLOCK iosb;
    HANDLE h = NULL;
    LARGE_INTEGER off;

    RtlInitUnicodeString(&up, EVIO_INPUT_REPORT_PATH);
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

static void ev_i_cfg_refresh(PEVIO_INPUT_DEVEXT d)
{
    ULONG got = HalGetBusDataByOffset(PCIConfiguration, d->Bus, d->Slot, d->cfg, 0, 256);
    if (got < 256)
        RtlZeroMemory(d->cfg + got, 256 - got);
}

static uint32_t h_pci_read_config(void *ctx, uint16_t off, uint8_t len)
{
    PEVIO_INPUT_DEVEXT d = (PEVIO_INPUT_DEVEXT)ctx;
    uint32_t val = 0;
    if (len > 4) len = 4;
    if (off + len > 256) return 0;
    ev_i_cfg_refresh(d);
    RtlCopyMemory(&val, &d->cfg[off], len);
    return val;
}

static void h_pci_write_config(void *ctx, uint16_t off, uint8_t len, uint32_t val)
{
    PEVIO_INPUT_DEVEXT d = (PEVIO_INPUT_DEVEXT)ctx;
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

static void ev_i_map_bars(PEVIO_INPUT_DEVEXT d)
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

        ev_i_cfg_refresh(d);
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

static void ev_i_unmap_bars(PEVIO_INPUT_DEVEXT d)
{
    int i;
    for (i = 0; i < 6; i++) {
        if (d->bars[i]) {
            MmUnmapIoSpace(d->bars[i], d->bar_sizes[i]);
            d->bars[i] = NULL;
        }
    }
}

static NTSTATUS ev_i_hw_start(PEVIO_INPUT_DEVEXT d)
{
    uint16_t cmd = 0;
    int32_t rc;

    ev_i_map_bars(d);
    ev_i_cfg_refresh(d);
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

    d->inst = virtio_input_alloc_inst();
    if (d->inst < 0)
        return STATUS_UNSUCCESSFUL;
    rc = virtio_input_init_pci_inst(d->inst, &d->hal, &d->barmap);
    ev_i_report_num("init_rc", (unsigned long)rc);
    if (rc != 0) {
        virtio_input_free_inst(d->inst);
        d->inst = -1;
        return STATUS_UNSUCCESSFUL;
    }
    d->HwReady = TRUE;
    return STATUS_SUCCESS;
}

static void ev_i_hw_stop(PEVIO_INPUT_DEVEXT d)
{
    if (d->HwReady) {
        if (d->inst >= 0)
            virtio_input_shutdown_inst(d->inst);
        if (d->inst >= 0)
            virtio_input_free_inst(d->inst);
        d->inst = -1;
        d->HwReady = FALSE;
    }
    ev_i_unmap_bars(d);
}

/* ---- IRP handlers ---- */

static NTSTATUS ev_i_pnp(PDEVICE_OBJECT fdo, PIRP irp)
{
    PEVIO_INPUT_DEVEXT d = (PEVIO_INPUT_DEVEXT)fdo->DeviceExtension;
    PIO_STACK_LOCATION sp = IoGetCurrentIrpStackLocation(irp);
    NTSTATUS st = STATUS_SUCCESS;

    switch (sp->MinorFunction) {
    case IRP_MN_START_DEVICE:
        ev_i_report("START_DEVICE");
        ev_i_report_num("bus", d->Bus);
        ev_i_report_num("slot", d->Slot);
        ev_i_report_num("hw_start", (unsigned long)ev_i_hw_start(d));
        d->Started = TRUE;
        {
            uint8_t name[64];
            RtlZeroMemory(name, sizeof(name));
            if (d->HwReady) {
                virtio_input_name_inst(d->inst, name, sizeof(name) - 1);
                ev_i_report((const char *)name);
            }
            ev_i_report_num("inst", (unsigned long)(d->inst < 0 ? 0xffffffffu : (ULONG)d->inst));
            ev_i_report_num("feats_lo", (unsigned long)(virtio_input_features_inst(d->inst) & 0xffffffffULL));
        }
        ev_i_report_flush();
        IoSkipCurrentIrpStackLocation(irp);
        return IoCallDriver(d->Lower, irp);
    case IRP_MN_STOP_DEVICE:
        if (d->Started) {
            ev_i_hw_stop(d);
            d->Started = FALSE;
        }
        IoSkipCurrentIrpStackLocation(irp);
        return IoCallDriver(d->Lower, irp);
    case IRP_MN_REMOVE_DEVICE:
        if (d->Started) {
            ev_i_hw_stop(d);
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

static NTSTATUS ev_i_power(PDEVICE_OBJECT fdo, PIRP irp)
{
    PEVIO_INPUT_DEVEXT d = (PEVIO_INPUT_DEVEXT)fdo->DeviceExtension;
    PoStartNextPowerIrp(irp);
    IoSkipCurrentIrpStackLocation(irp);
    return PoCallDriver(d->Lower, irp);
}

static NTSTATUS ev_i_create(PDEVICE_OBJECT dev, PIRP irp)
{
    (void)dev;
    irp->IoStatus.Status = STATUS_SUCCESS;
    irp->IoStatus.Information = 0;
    IoCompleteRequest(irp, IO_NO_INCREMENT);
    return STATUS_SUCCESS;
}

static NTSTATUS ev_i_ioctl(PDEVICE_OBJECT dev, PIRP irp)
{
    PIO_STACK_LOCATION sp = IoGetCurrentIrpStackLocation(irp);
    PEVIO_INPUT_DEVEXT d = g_Ext;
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
    ExAcquireFastMutex(&g_input_lock);
    switch (code) {
    case IOCTL_EVIO_INPUT_QUERY: {
        uint64_t feats;
        uint8_t name[64];
        uint8_t evkey[128];
        uint32_t has_key = 0;
        if (outlen < 4 + 16 + 64) { st = STATUS_BUFFER_TOO_SMALL; break; }
        feats = virtio_input_features_inst(d->inst);
        RtlZeroMemory(name, sizeof(name));
        virtio_input_name_inst(d->inst, name, sizeof(name) - 1);
        RtlZeroMemory(evkey, sizeof(evkey));
        if (virtio_input_evbits_inst(d->inst, 1, evkey) == 0) {
            for (int i = 0; i < 128; i++)
                if (evkey[i]) { has_key = 1; break; }
        }
        buf[0] = 1;
        buf[1] = (ULONG)(feats & 0xffffffffULL);
        buf[2] = (ULONG)(feats >> 32);
        buf[3] = has_key;
        RtlCopyMemory((uint8_t *)buf + 16, name, 64);
        irp->IoStatus.Information = 16 + 64;
        break;
    }
    case IOCTL_EVIO_INPUT_READ: {
        uint8_t ev[8];
        int32_t rc;
        if (outlen < 16) { st = STATUS_BUFFER_TOO_SMALL; break; }
        RtlZeroMemory(ev, sizeof(ev));
        rc = virtio_input_read_inst(d->inst, ev);
        buf[0] = (ULONG)rc;
        buf[1] = (ULONG)(ev[0] | (ev[1] << 8));
        buf[2] = (ULONG)(ev[2] | (ev[3] << 8));
        buf[3] = (ULONG)(ev[4] | (ev[5] << 8) | (ev[6] << 16) | ((ULONG)ev[7] << 24));
        irp->IoStatus.Information = 16;
        break;
    }
    case IOCTL_EVIO_INPUT_WAIT: {
        uint8_t ev[8];
        uint32_t timeout_us = (inlen >= 4) ? buf[0] : 100000;
        int32_t rc;
        if (outlen < 16) { st = STATUS_BUFFER_TOO_SMALL; break; }
        RtlZeroMemory(ev, sizeof(ev));
        rc = virtio_input_wait_inst(d->inst, ev, timeout_us);
        buf[0] = (ULONG)rc;
        buf[1] = (ULONG)(ev[0] | (ev[1] << 8));
        buf[2] = (ULONG)(ev[2] | (ev[3] << 8));
        buf[3] = (ULONG)(ev[4] | (ev[5] << 8) | (ev[6] << 16) | ((ULONG)ev[7] << 24));
        irp->IoStatus.Information = 16;
        break;
    }
    case IOCTL_EVIO_INPUT_EVBITS: {
        uint8_t ty = (inlen >= 4) ? (uint8_t)buf[0] : 1;
        uint8_t bm[128];
        int32_t rc;
        if (outlen < 4 + 128) { st = STATUS_BUFFER_TOO_SMALL; break; }
        RtlZeroMemory(bm, sizeof(bm));
        rc = virtio_input_evbits_inst(d->inst, ty, bm);
        buf[0] = (ULONG)rc;
        RtlCopyMemory((uint8_t *)buf + 4, bm, 128);
        irp->IoStatus.Information = 4 + 128;
        break;
    }
    default:
        st = STATUS_INVALID_DEVICE_REQUEST;
        break;
    }
    ExReleaseFastMutex(&g_input_lock);
    if (st == STATUS_SUCCESS)
        InterlockedIncrement(&d->calls);
    irp->IoStatus.Status = st;
    IoCompleteRequest(irp, IO_NO_INCREMENT);
    return st;
}

static NTSTATUS ev_i_add_device(PDRIVER_OBJECT drv, PDEVICE_OBJECT pdo)
{
    PDEVICE_OBJECT fdo = NULL;
    PEVIO_INPUT_DEVEXT d;
    NTSTATUS st;
    ULONG bus = 0, addr = 0, len = 0;

    st = IoCreateDevice(drv, sizeof(EVIO_INPUT_DEVEXT), NULL, FILE_DEVICE_UNKNOWN,
                        FILE_DEVICE_SECURE_OPEN, FALSE, &fdo);
    if (!NT_SUCCESS(st))
        return st;
    d = (PEVIO_INPUT_DEVEXT)fdo->DeviceExtension;
    RtlZeroMemory(d, sizeof(*d));
    d->inst = -1;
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
    ev_i_report("ADD_DEVICE");
    ev_i_report_num("bus", d->Bus);
    ev_i_report_num("slot", d->Slot);
    return STATUS_SUCCESS;
}

static VOID ev_i_unload(PDRIVER_OBJECT drv)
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
    ExInitializeFastMutex(&g_input_lock);
    ev_i_report("DriverEntry enter");
    for (i = 0; i < IRP_MJ_MAXIMUM_FUNCTION; i++)
        drv->MajorFunction[i] = NULL;
    drv->DriverUnload = ev_i_unload;
    drv->DriverExtension->AddDevice = ev_i_add_device;
    drv->MajorFunction[IRP_MJ_CREATE] = ev_i_create;
    drv->MajorFunction[IRP_MJ_CLOSE] = ev_i_create;
    drv->MajorFunction[IRP_MJ_CLEANUP] = ev_i_create;
    drv->MajorFunction[IRP_MJ_DEVICE_CONTROL] = ev_i_ioctl;
    drv->MajorFunction[IRP_MJ_PNP] = ev_i_pnp;
    drv->MajorFunction[IRP_MJ_POWER] = ev_i_power;

    RtlInitUnicodeString(&devname, L"\\Device\\EvioInput");
    st = IoCreateDevice(drv, 0, &devname, FILE_DEVICE_UNKNOWN, FILE_DEVICE_SECURE_OPEN, FALSE, &ctl);
    if (!NT_SUCCESS(st))
        return st;
    ctl->Flags |= DO_BUFFERED_IO;
    RtlInitUnicodeString(&symname, L"\\DosDevices\\EvioInput");
    st = IoCreateSymbolicLink(&symname, &devname);
    if (!NT_SUCCESS(st)) {
        IoDeleteDevice(ctl);
        return st;
    }
    ev_i_report("DriverEntry");
    ev_i_report_flush();
    return STATUS_SUCCESS;
}
