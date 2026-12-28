/*
 * evio_gpu_hw.c — Windows virtio-gpu 2D hardware glue for the EvioGpu display-only driver.
 *
 * Brings up the 1af4:1050 function directly via the DXGKRNL_INTERFACE (PCI config space + BAR
 * mappings) and drives it through the portable Rust core's virtio_gpu_* C ABI.
 */
#include "evio_gpu_hw.h"

#define EVIO_GPU_TAG 'pEvG'

static int evio_gpu_dma_alloc(VOID* ctx, size_t len, size_t align, struct DmaBuf* out)
{
    PHYSICAL_ADDRESS highest;
    SIZE_T size;
    PVOID virt;
    PHYSICAL_ADDRESS pa;
    (VOID)ctx; (VOID)align;

    size = (len + PAGE_SIZE - 1) & ~(SIZE_T)(PAGE_SIZE - 1);
    highest.QuadPart = 0xFFFFFFFFULL;
    virt = MmAllocateContiguousMemory(size, highest);
    if (!virt)
        return 0;
    RtlZeroMemory(virt, size);
    pa = MmGetPhysicalAddress(virt);
    if (!pa.QuadPart) {
        MmFreeContiguousMemory(virt);
        return 0;
    }
    out->virt = (UINT8*)virt;
    out->dma = (UINT64)pa.QuadPart;
    out->len = size;
    return 1;
}

static void evio_gpu_dma_free(VOID* ctx, const struct DmaBuf* b)
{
    (VOID)ctx;
    if (b && b->virt)
        MmFreeContiguousMemory(b->virt);
}

static void evio_gpu_dma_sync(VOID* ctx, const struct DmaBuf* b)
{
    (VOID)ctx; (VOID)b;
}

static UINT64 evio_gpu_now_us(VOID* ctx)
{
    LARGE_INTEGER c, f;
    (VOID)ctx;
    f = KeQueryPerformanceCounter(&c);
    if (!f.QuadPart)
        return 0;
    return (UINT64)((c.QuadPart / f.QuadPart) * 1000000ULL +
                    ((c.QuadPart % f.QuadPart) * 1000000ULL) / f.QuadPart);
}

static void evio_gpu_delay_us(VOID* ctx, UINT32 us)
{
    (VOID)ctx;
    KeStallExecutionProcessor(us);
}

static size_t evio_gpu_page_size(VOID* ctx) { (VOID)ctx; return PAGE_SIZE; }

static void evio_gpu_log(VOID* ctx, UINT8 level, const UINT8* msg, size_t len)
{
    (VOID)ctx; (VOID)level; (VOID)msg; (VOID)len;
}

static UINT32 evio_gpu_pci_read(VOID* ctx, UINT16 off, UINT8 len)
{
    struct EvioGpuHw* hw = (struct EvioGpuHw*)ctx;
    UINT32 v = 0;
    ULONG got = 0;
    if (len > 4) len = 4;
    hw->dxgk->DxgkCbReadDeviceSpace(hw->device_handle, DXGK_WHICHSPACE_CONFIG,
                                    &v, off, len, &got);
    return v;
}

static VOID evio_gpu_pci_write(VOID* ctx, UINT16 off, UINT8 len, UINT32 v)
{
    struct EvioGpuHw* hw = (struct EvioGpuHw*)ctx;
    ULONG wrote = 0;
    if (len > 4) len = 4;
    hw->dxgk->DxgkCbWriteDeviceSpace(hw->device_handle, DXGK_WHICHSPACE_CONFIG,
                                     &v, off, len, &wrote);
}


#include <ntddk.h>

#define EVIO_GPU_CTL_DEVICE_NAME   L"\\Device\\EvioGpuCtl"
#define EVIO_GPU_CTL_SYMLINK_NAME  L"\\??\\EvioGpuCtl"
/* CTL_CODE(FILE_DEVICE_UNKNOWN, 0x800|n, METHOD_BUFFERED, FILE_ANY_ACCESS) */
#define EVIO_GPU_IOCTL_INFO    CTL_CODE(FILE_DEVICE_UNKNOWN, 0x800, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define EVIO_GPU_IOCTL_RESIZE  CTL_CODE(FILE_DEVICE_UNKNOWN, 0x801, METHOD_BUFFERED, FILE_ANY_ACCESS)

typedef struct _EVIO_GPU_MODE {
    UINT32 width;
    UINT32 height;
} EVIO_GPU_MODE;

static struct EvioGpuHw* gEvioGpuCtlHw;

static NTSTATUS NTAPI evio_gpu_ctl_dispatch(PDEVICE_OBJECT dev, PIRP irp)
{
    PIO_STACK_LOCATION sp = IoGetCurrentIrpStackLocation(irp);
    NTSTATUS status = STATUS_INVALID_DEVICE_REQUEST;
    ULONG_PTR info = 0;

    if (sp->MajorFunction == IRP_MJ_CREATE || sp->MajorFunction == IRP_MJ_CLOSE ||
        sp->MajorFunction == IRP_MJ_CLEANUP) {
        status = STATUS_SUCCESS;
    } else if (sp->MajorFunction == IRP_MJ_DEVICE_CONTROL) {
        ULONG code = sp->Parameters.DeviceIoControl.IoControlCode;
        ULONG inlen = sp->Parameters.DeviceIoControl.InputBufferLength;
        ULONG outlen = sp->Parameters.DeviceIoControl.OutputBufferLength;
        if (!gEvioGpuCtlHw) {
            status = STATUS_DEVICE_NOT_READY;
        } else if (code == EVIO_GPU_IOCTL_INFO && outlen >= sizeof(EVIO_GPU_MODE) &&
                   irp->AssociatedIrp.SystemBuffer) {
            EVIO_GPU_MODE* m = (EVIO_GPU_MODE*)irp->AssociatedIrp.SystemBuffer;
            m->width = gEvioGpuCtlHw->width;
            m->height = gEvioGpuCtlHw->height;
            info = sizeof(EVIO_GPU_MODE);
            status = STATUS_SUCCESS;
        } else if (code == EVIO_GPU_IOCTL_RESIZE && inlen >= sizeof(EVIO_GPU_MODE) &&
                   irp->AssociatedIrp.SystemBuffer) {
            EVIO_GPU_MODE* m = (EVIO_GPU_MODE*)irp->AssociatedIrp.SystemBuffer;
            UINT32 w = m->width, h = m->height;
            if (w == 0 || h == 0 || w > 4096 || h > 4096) {
                status = STATUS_INVALID_PARAMETER;
            } else {
                gEvioGpuCtlHw->want_w = w;
                gEvioGpuCtlHw->want_h = h;
                if (gEvioGpuCtlHw->mode_req_cb)
                    gEvioGpuCtlHw->mode_req_cb(gEvioGpuCtlHw->mode_req_ctx);
                m->width = gEvioGpuCtlHw->width;
                m->height = gEvioGpuCtlHw->height;
                info = sizeof(EVIO_GPU_MODE);
                status = STATUS_SUCCESS;
            }
        }
    }
    irp->IoStatus.Status = status;
    irp->IoStatus.Information = info;
    IofCompleteRequest(irp, IO_NO_INCREMENT);
    return status;
}

/* The display miniport's DRIVER_OBJECT belongs to dxgkrnl (DxgkInitializeDisplayOnlyDriver
 * installs its own dispatch table on it).  Overwriting MajorFunction there breaks the WDDM
 * PnP/IRP dispatch and hangs boot, so the control device lives on a separate driver object
 * created with IoCreateDriver. */
static NTSTATUS NTAPI evio_gpu_ctl_driver_init(PDRIVER_OBJECT driver, PUNICODE_STRING regpath)
{
    UNICODE_STRING devname, symname;
    PDEVICE_OBJECT dev = NULL;
    NTSTATUS st;
    (VOID)regpath;

    RtlInitUnicodeString(&devname, EVIO_GPU_CTL_DEVICE_NAME);
    RtlInitUnicodeString(&symname, EVIO_GPU_CTL_SYMLINK_NAME);
    st = IoCreateDevice(driver, 0, &devname, FILE_DEVICE_UNKNOWN, 0, FALSE, &dev);
    if (!NT_SUCCESS(st))
        return st;
    dev->Flags |= DO_BUFFERED_IO;
    dev->Flags &= ~DO_DEVICE_INITIALIZING;
    driver->MajorFunction[IRP_MJ_CREATE] = evio_gpu_ctl_dispatch;
    driver->MajorFunction[IRP_MJ_CLOSE] = evio_gpu_ctl_dispatch;
    driver->MajorFunction[IRP_MJ_CLEANUP] = evio_gpu_ctl_dispatch;
    driver->MajorFunction[IRP_MJ_DEVICE_CONTROL] = evio_gpu_ctl_dispatch;
    st = IoCreateSymbolicLink(&symname, &devname);
    return STATUS_SUCCESS;
}

NTSTATUS IoCreateDriver(PUNICODE_STRING DriverName, PDRIVER_INITIALIZE InitializationRoutine);

VOID EvioGpuCreateControlDevice(PDRIVER_OBJECT driver)
{
    UNICODE_STRING drvname;
    NTSTATUS st;
    (VOID)driver;
    RtlInitUnicodeString(&drvname, L"\\Driver\\EvioGpuCtl");
    st = IoCreateDriver(&drvname, evio_gpu_ctl_driver_init);
}

struct EvioGpuHw* evio_gpu_hw_create(const DXGKRNL_INTERFACE* dxgk, HANDLE dev_handle)
{
    struct EvioGpuHw* hw;
    if (!dxgk)
        return NULL;
    hw = (struct EvioGpuHw*)ExAllocatePoolZero(NonPagedPool, sizeof(*hw), EVIO_GPU_TAG);
    if (!hw)
        return NULL;
    hw->dxgk = dxgk;
    hw->device_handle = dev_handle;
    hw->hal.ctx = hw;
    hw->hal.mmio_read8 = evio_gpu_mmio_r8;
    hw->hal.mmio_write8 = evio_gpu_mmio_w8;
    hw->hal.mmio_read16 = evio_gpu_mmio_r16;
    hw->hal.mmio_write16 = evio_gpu_mmio_w16;
    hw->hal.mmio_read32 = evio_gpu_mmio_r32;
    hw->hal.mmio_write32 = evio_gpu_mmio_w32;
    hw->hal.pci_read_config = evio_gpu_pci_read;
    hw->hal.pci_write_config = evio_gpu_pci_write;
    hw->hal.dma_alloc = evio_gpu_dma_alloc;
    hw->hal.dma_free = evio_gpu_dma_free;
    hw->hal.dma_sync_for_device = evio_gpu_dma_sync;
    hw->hal.dma_sync_for_cpu = evio_gpu_dma_sync;
    hw->hal.now_us = evio_gpu_now_us;
    hw->hal.delay_us = evio_gpu_delay_us;
    hw->hal.page_size = evio_gpu_page_size;
    hw->hal.log = evio_gpu_log;
    return hw;
}

VOID evio_gpu_hw_destroy(struct EvioGpuHw* hw)
{
    if (!hw)
        return;
    evio_gpu_hw_stop(hw);
    ExFreePoolWithTag(hw, EVIO_GPU_TAG);
}

/*
 * Map BARs 0..5 from PCI config space through DxgkCbMapMemory.
 * virtio-gpu (1af4:1050 modern) layout: BAR0 = 8 MiB VGA VRAM, BAR2 = 32 KiB modern virtio
 * windows + Bochs DISPI, BAR4 = 8 KiB MSI-X.  Sizes are fixed by the device model, so avoid
 * writing config space (the PnP bus owner may object on some systems).
 */
static BOOLEAN evio_gpu_map_bars(struct EvioGpuHw* hw)
{
    static const ULONG bar_size[6] = { 0x00800000u, 0x1000u, 0x4000u, 0x1000u, 0x2000u, 0x1000u };
    ULONG i;
    RtlZeroMemory(&hw->bars, sizeof(hw->bars));
    for (i = 0; i < 6; i++) {
        UINT32 bar = evio_gpu_cfg_read32(hw, 0x10 + i * 4);
        UINT32 type = (bar >> 1) & 3;
        UINT64 addr;
        ULONG len;
        PHYSICAL_ADDRESS pa;
        PVOID virt;
        NTSTATUS st;

        if (bar & 1)
            continue; /* I/O BAR */
        if (type == 1)
            continue;
        addr = (UINT64)(bar & ~0xfu);
        if (type == 2 && i < 5) {
            addr |= ((UINT64)evio_gpu_cfg_read32(hw, 0x10 + (i + 1) * 4) << 32);
        }
        if (addr == 0)
            continue;
        len = bar_size[i];
        pa.QuadPart = (LONGLONG)addr;
        st = hw->dxgk->DxgkCbMapMemory(hw->device_handle, pa, len, FALSE, FALSE,
                                       MmNonCached, &virt);
        if (!NT_SUCCESS(st) || !virt)
            continue;
        hw->bar_map[i] = virt;
        hw->bar_len[i] = len;
        hw->bars.bases[i] = (size_t)virt;
        if (type == 2 && i < 5) {
            hw->bars.bases[i + 1] = (size_t)virt;
            i++;
        }
    }
    return hw->bars.bases[2] != 0;
}

BOOLEAN evio_gpu_hw_start(struct EvioGpuHw* hw)
{
    UINT32 x = 0, y = 0, w = 0, h = 0;
    int32_t rc;

    if (!hw || hw->started)
        return FALSE;
    if (evio_gpu_cfg_read16(hw, 0x00) != EVIO_GPU_VENDOR_ID ||
        evio_gpu_cfg_read16(hw, 0x02) != EVIO_GPU_DEVICE_ID)
        return FALSE;
    /* Enable memory space + bus master, disable INTx (MSI-X only). */
    evio_gpu_cfg_write16(hw, 0x04, (UINT16)((evio_gpu_cfg_read16(hw, 0x04) | 6) & ~0x400));
    if (!evio_gpu_map_bars(hw))
        return FALSE;
    rc = virtio_gpu_init_pci(&hw->hal, &hw->bars);
    if (rc != 0) {
        DbgPrint("evio-gpu: virtio_gpu_init_pci -> %d\n", rc);
        return FALSE;
    }
    (VOID)virtio_gpu_display_info(&x, &y, &w, &h);
    if (!w || !h) {
        w = EVIO_GPU_DEFAULT_W;
        h = EVIO_GPU_DEFAULT_H;
    }
    if (virtio_gpu_framebuffer_init(w, h) != 0) {
        DbgPrint("evio-gpu: framebuffer_init %ux%u failed\n", w, h);
        virtio_gpu_shutdown();
        return FALSE;
    }
    hw->width = virtio_gpu_width();
    hw->height = virtio_gpu_height();
    hw->stride = virtio_gpu_stride();
    hw->started = TRUE;
    gEvioGpuCtlHw = hw;
    DbgPrint("evio-gpu: started %ux%u stride=%u fb=%p\n", hw->width, hw->height, hw->stride,
             virtio_gpu_framebuffer());
    return TRUE;
}

VOID evio_gpu_hw_stop(struct EvioGpuHw* hw)
{
    if (!hw)
        return;
    if (gEvioGpuCtlHw == hw)
        gEvioGpuCtlHw = NULL;
    if (hw->started) {
        virtio_gpu_shutdown();
        hw->started = FALSE;
    }
    /* BAR mappings are released by the DXGK callback when the device is torn down; unmap here
     * through the same owner is not required (DxgkCbUnmapMemory has no per-call entry). */
}

int32_t evio_gpu_hw_resize(struct EvioGpuHw* hw, UINT32 w, UINT32 h)
{
    int32_t rc;
    if (!hw || !hw->started)
        return -19;
    rc = virtio_gpu_resize(w, h);
    if (rc == 0) {
        hw->width = virtio_gpu_width();
        hw->height = virtio_gpu_height();
        hw->stride = virtio_gpu_stride();
    }
    return rc;
}

int32_t evio_gpu_hw_flush_rects(struct EvioGpuHw* hw, const RECT* rects, ULONG count)
{
    ULONG i;
    int32_t rc = 0;
    if (!hw || !hw->started)
        return -19;
    if (count == 0)
        return virtio_gpu_flush();
    for (i = 0; i < count; i++) {
        LONG x0 = rects[i].left, y0 = rects[i].top;
        LONG x1 = rects[i].right, y1 = rects[i].bottom;
        if (x0 < 0) x0 = 0;
        if (y0 < 0) y0 = 0;
        if ((UINT32)x1 > hw->width) x1 = (LONG)hw->width;
        if ((UINT32)y1 > hw->height) y1 = (LONG)hw->height;
        if (x1 <= x0 || y1 <= y0)
            continue;
        rc = virtio_gpu_flush_rect((UINT32)x0, (UINT32)y0, (UINT32)(x1 - x0), (UINT32)(y1 - y0));
        if (rc < 0)
            break;
    }
    return rc;
}
