/* evio_blk_hw.c - HalTable + BAR/DMA glue for evio_blk.sys (StorPort miniport). */
#include <ntddk.h>
unsigned char __inbyte(unsigned short);
void __outbyte(unsigned short, unsigned char);
#include <storport.h>

#include <stdint.h>
#include <stddef.h>
#include "evio_blk_hw.h"

extern void evio_blk_hw_trace_dbg(const char *s);

static PEVIO_BLK_ADAPTER g_evio_blk_adapter;

/* Phase G: separate control device (\Device\EvioBlkCtl) for evcore.sys VOLUME_ADD/REMOVE.
 * The StorPort miniport DRIVER_OBJECT belongs to storport.sys, so the control device lives on
 * its own driver object created with IoCreateDriver (same pattern as evio-gpu). */
#define EVIO_BLK_CTL_DEVICE_NAME   L"\\Device\\EvioBlkCtl"
#define EVIO_BLK_CTL_SYMLINK_NAME  L"\\??\\EvioBlkCtl"
/* CTL_CODE(FILE_DEVICE_UNKNOWN=0x22, 0x900|n, METHOD_BUFFERED, FILE_ANY_ACCESS) */
#define EVIO_BLK_IOCTL_ADD     CTL_CODE(FILE_DEVICE_UNKNOWN, 0x900, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define EVIO_BLK_IOCTL_REMOVE  CTL_CODE(FILE_DEVICE_UNKNOWN, 0x901, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define EVIO_BLK_IOCTL_LIST    CTL_CODE(FILE_DEVICE_UNKNOWN, 0x902, METHOD_BUFFERED, FILE_ANY_ACCESS)

typedef struct _EVIO_BLK_VOL_REQ {
    UINT32 volume;
    UINT32 read_only;
    UINT64 sectors;
} EVIO_BLK_VOL_REQ;

typedef struct _EVIO_BLK_VOL_LIST {
    UINT32 count;
    UINT32 ids[EVIO_BLK_MAX_LUNS];
    UINT64 sectors[EVIO_BLK_MAX_LUNS];
} EVIO_BLK_VOL_LIST;

NTSTATUS IoCreateDriver(PUNICODE_STRING DriverName, PDRIVER_INITIALIZE InitializationRoutine);

static NTSTATUS NTAPI evio_blk_ctl_dispatch(PDEVICE_OBJECT dev, PIRP irp)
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
        ULONG inlen = sp->Parameters.DeviceIoControl.InputBufferLength;
        ULONG outlen = sp->Parameters.DeviceIoControl.OutputBufferLength;
        PVOID buf = irp->AssociatedIrp.SystemBuffer;
        if (!g_evio_blk_adapter) {
            status = STATUS_DEVICE_NOT_READY;
        } else if (code == EVIO_BLK_IOCTL_ADD && inlen >= sizeof(EVIO_BLK_VOL_REQ) && buf) {
            EVIO_BLK_VOL_REQ *r = (EVIO_BLK_VOL_REQ *)buf;
            INT32 rc = evio_blk_hw_volume_add(r->volume, r->sectors, (UINT8)r->read_only);
            status = rc == 0 ? STATUS_SUCCESS : STATUS_UNSUCCESSFUL;
            info = sizeof(EVIO_BLK_VOL_REQ);
        } else if (code == EVIO_BLK_IOCTL_REMOVE && inlen >= sizeof(EVIO_BLK_VOL_REQ) && buf) {
            EVIO_BLK_VOL_REQ *r = (EVIO_BLK_VOL_REQ *)buf;
            INT32 rc = evio_blk_hw_volume_remove(r->volume);
            status = rc == 0 ? STATUS_SUCCESS : STATUS_UNSUCCESSFUL;
            info = sizeof(EVIO_BLK_VOL_REQ);
        } else if (code == EVIO_BLK_IOCTL_LIST && outlen >= sizeof(EVIO_BLK_VOL_LIST) && buf) {
            EVIO_BLK_VOL_LIST *l = (EVIO_BLK_VOL_LIST *)buf;
            UINT32 i;
            l->count = 0;
            for (i = 0; i < EVIO_BLK_MAX_LUNS; i++) {
                if (g_evio_blk_adapter->vols[i].present) {
                    l->ids[l->count] = g_evio_blk_adapter->vols[i].id;
                    l->sectors[l->count] = g_evio_blk_adapter->vols[i].sectors;
                    l->count++;
                }
            }
            info = sizeof(EVIO_BLK_VOL_LIST);
            status = STATUS_SUCCESS;
        }
    }
    irp->IoStatus.Status = status;
    irp->IoStatus.Information = info;
    IofCompleteRequest(irp, IO_NO_INCREMENT);
    return status;
}

static NTSTATUS NTAPI evio_blk_ctl_driver_init(PDRIVER_OBJECT driver, PUNICODE_STRING regpath)
{
    UNICODE_STRING devname, symname;
    PDEVICE_OBJECT dev = NULL;
    NTSTATUS st;
    (void)regpath;

    RtlInitUnicodeString(&devname, EVIO_BLK_CTL_DEVICE_NAME);
    RtlInitUnicodeString(&symname, EVIO_BLK_CTL_SYMLINK_NAME);
    st = IoCreateDevice(driver, 0, &devname, FILE_DEVICE_UNKNOWN, 0, FALSE, &dev);
    if (!NT_SUCCESS(st))
        return st;
    dev->Flags |= DO_BUFFERED_IO;
    dev->Flags &= ~DO_DEVICE_INITIALIZING;
    driver->MajorFunction[IRP_MJ_CREATE] = evio_blk_ctl_dispatch;
    driver->MajorFunction[IRP_MJ_CLOSE] = evio_blk_ctl_dispatch;
    driver->MajorFunction[IRP_MJ_CLEANUP] = evio_blk_ctl_dispatch;
    driver->MajorFunction[IRP_MJ_DEVICE_CONTROL] = evio_blk_ctl_dispatch;
    st = IoCreateSymbolicLink(&symname, &devname);
    return STATUS_SUCCESS;
}

VOID evio_blk_ctl_create(PVOID driver_obj)
{
    UNICODE_STRING drvname;
    (void)driver_obj;
    RtlInitUnicodeString(&drvname, L"\\Driver\\EvioBlkCtl");
    (VOID)IoCreateDriver(&drvname, evio_blk_ctl_driver_init);
}

PEVIO_BLK_ADAPTER evio_blk_hw_active(void) { return g_evio_blk_adapter; }

BOOLEAN evio_blk_hw_lun_present(PEVIO_BLK_ADAPTER a, UINT32 lun, UINT64 *sectors, UINT8 *ro)
{
    if (!a || !a->ready || lun >= EVIO_BLK_MAX_LUNS)
        return FALSE;
    if (!a->vols[lun].present)
        return FALSE;
    if (sectors) *sectors = a->vols[lun].sectors;
    if (ro) *ro = a->vols[lun].read_only;
    return TRUE;
}

INT32 evio_blk_hw_volume_add(UINT32 id, UINT64 sectors, UINT8 read_only)
{
    PEVIO_BLK_ADAPTER a = g_evio_blk_adapter;
    if (!a || !a->ready)
        return -19;
    if (id == 0 || id >= EVIO_BLK_MAX_LUNS || sectors == 0)
        return -22;
    if (a->vols[id].present)
        return -17;
    a->vols[id].id = id;
    a->vols[id].sectors = sectors;
    a->vols[id].read_only = read_only;
    a->vols[id].present = 1;
    evio_blk_hw_notify_change(a);
    return 0;
}

INT32 evio_blk_hw_volume_remove(UINT32 id)
{
    PEVIO_BLK_ADAPTER a = g_evio_blk_adapter;
    if (!a || !a->ready)
        return -19;
    if (id == 0 || id >= EVIO_BLK_MAX_LUNS)
        return -22;
    if (!a->vols[id].present)
        return -2;
    a->vols[id].present = 0;
    a->vols[id].sectors = 0;
    evio_blk_hw_notify_change(a);
    return 0;
}

VOID evio_blk_hw_notify_change(PEVIO_BLK_ADAPTER a)
{
    if (!a || !a->StorExt)
        return;
    /* Tell the port driver the target's LUN list changed; it re-issues REPORT LUNS. */
    StorPortNotification(BusChangeDetected, a->StorExt, (UCHAR)0);
}

static uint8_t h_mmio_read8(void *ctx, size_t a) { (void)ctx; return *(volatile uint8_t *)a; }
static void h_mmio_write8(void *ctx, size_t a, uint8_t v) { (void)ctx; *(volatile uint8_t *)a = v; }
static uint16_t h_mmio_read16(void *ctx, size_t a) { (void)ctx; return *(volatile uint16_t *)a; }
static void h_mmio_write16(void *ctx, size_t a, uint16_t v) { (void)ctx; *(volatile uint16_t *)a = v; }
static uint32_t h_mmio_read32(void *ctx, size_t a) { (void)ctx; return *(volatile uint32_t *)a; }
static void h_mmio_write32(void *ctx, size_t a, uint32_t v) { (void)ctx; *(volatile uint32_t *)a = v; }

/* StorPortGetBusData has no offset argument: read the 256-byte config snapshot once.
 * Every call turns into ~64 ECAM (MMCONFIG) MMIO exits in the guest kernel HAL; the Rust
 * virtio core re-parses the PCI capability list on every I/O (VirtioPci::probe in
 * submit_vol), so refreshing per read caused thousands of VM exits per disk request and
 * starved Windows boot. The config space is static for the adapter lifetime; writes are
 * mirrored into the cache below. */
static void evio_blk_cfg_refresh(EVIO_BLK_ADAPTER *a)
{
    ULONG got;
    memset(a->cfg, 0, sizeof(a->cfg));
    got = StorPortGetBusData(a->StorExt, PCIConfiguration, a->Bus, a->Slot, a->cfg, 256);
    (void)got;
}


static uint32_t h_pci_read_config(void *ctx, uint16_t off, uint8_t len)
{
    EVIO_BLK_ADAPTER *a = (EVIO_BLK_ADAPTER *)ctx;
    uint32_t val = 0;
    if (len > 4) len = 4;
    if (off + len > 256) return 0;
    memcpy(&val, &a->cfg[off], len);
    return val;
}

static void h_pci_write_config(void *ctx, uint16_t off, uint8_t len, uint32_t val)
{
    EVIO_BLK_ADAPTER *a = (EVIO_BLK_ADAPTER *)ctx;
    if (len > 4) len = 4;
    StorPortSetBusDataByOffset(a->StorExt, PCIConfiguration, a->Bus, a->Slot, &val, off, len);
    if (off + len <= 256)
        memcpy(&a->cfg[off], &val, len);
}

static int h_dma_alloc(void *ctx, size_t len, size_t align, struct DmaBuf *out)
{
    PHYSICAL_ADDRESS hi, pa;
    size_t size;
    void *virt;
    (void)ctx; (void)align;
    if (len == 0) return 0;
    size = (len + PAGE_SIZE - 1) & ~(size_t)(PAGE_SIZE - 1);
    {
        EVIO_BLK_ADAPTER *a = (EVIO_BLK_ADAPTER *)ctx;
        if (a && a->uncached_va && a->uncached_used + size <= a->uncached_len) {
            out->virt = (uint8_t *)a->uncached_va + a->uncached_used;
            out->dma = a->uncached_pa + a->uncached_used;
            out->len = size;
            a->uncached_used += (ULONG)((size + 15) & ~(size_t)15);
            memset(out->virt, 0, size);
            return 1;
        }
    }
    hi.QuadPart = 0xFFFFFFFFULL;
    virt = MmAllocateContiguousMemory(size, hi);
    if (virt == NULL) return 0;
    memset(virt, 0, size);
    pa = MmGetPhysicalAddress(virt);
    if (pa.QuadPart == 0) { MmFreeContiguousMemory(virt); return 0; }
    out->virt = (uint8_t *)virt;
    out->dma = (uint64_t)pa.QuadPart;
    out->len = size;
    return 1;
}

static void h_dma_free(void *ctx, const struct DmaBuf *b)
{
    EVIO_BLK_ADAPTER *a = (EVIO_BLK_ADAPTER *)ctx;
    if (!b || !b->virt) return;
    if (a && a->uncached_va &&
        (uint8_t *)b->virt >= (uint8_t *)a->uncached_va &&
        (uint8_t *)b->virt < (uint8_t *)a->uncached_va + a->uncached_len)
        return; /* pool memory, not individually freed */
    MmFreeContiguousMemory(b->virt);
}

static void h_dma_sync(void *ctx, const struct DmaBuf *b) { (void)ctx; (void)b; }

static uint64_t h_now_us(void *ctx)
{
    LARGE_INTEGER c;
    (void)ctx;
    KeQueryPerformanceCounter(&c);
    return (uint64_t)c.QuadPart / 10;
}

/* Busy-wait on the performance counter instead of KeStallExecutionProcessor: the HAL
 * implementation of KeStallExecutionProcessor polls the HPET main counter, which is an
 * MMIO exit on every read (tens of thousands of exits/s while the driver polls for I/O
 * completion). KeQueryPerformanceCounter reads the TSC and stays in guest mode. */
static void h_delay_us(void *ctx, uint32_t us)
{
    LARGE_INTEGER freq, a, b;
    uint64_t ticks;
    (void)ctx;
    if (us == 0)
        return;
    freq.QuadPart = 0;
    a = KeQueryPerformanceCounter(&freq);
    if (freq.QuadPart <= 0) {
        KeStallExecutionProcessor(us);
        return;
    }
    ticks = (uint64_t)freq.QuadPart * (uint64_t)us / 1000000ULL;
    if (ticks == 0)
        ticks = 1;
    for (;;) {
        b = KeQueryPerformanceCounter(NULL);
        if ((uint64_t)(b.QuadPart - a.QuadPart) >= ticks)
            break;
    }
}
static size_t h_page_size(void *ctx) { (void)ctx; return PAGE_SIZE; }
static void h_log(void *ctx, uint8_t level, const uint8_t *msg, size_t len)
{
    (void)ctx; (void)level; (void)msg; (void)len;
}

static void map_bars(EVIO_BLK_ADAPTER *a)
{
    int i;
    memset(&a->barmap, 0, sizeof(a->barmap));
    for (i = 0; i < a->n_ranges && i < 6; i++) {
        uint64_t base = a->range_start[i];
        uint64_t size = a->range_len[i];
        PHYSICAL_ADDRESS pa;
        PVOID va;
        if (base == 0 || size == 0)
            continue;
        pa.QuadPart = (LONGLONG)base;
        va = MmMapIoSpace(pa, (SIZE_T)size, MmNonCached);
        if (!va)
            continue;
        a->bars[i] = va;
        a->bar_sizes[i] = (ULONG)size;
        a->barmap.bases[i] = (size_t)va;
    }
}

NTSTATUS evio_blk_hw_start(PEVIO_BLK_ADAPTER a, PVOID stor_ext, ULONG bus, ULONG slot)
{
    uint16_t cmd = 0;
    int32_t rc;
    evio_blk_hw_trace_dbg("hw_start enter\r\n");

    a->StorExt = stor_ext;
    a->Bus = bus;
    a->Slot = slot;
    a->virtio_inst = -1;

    map_bars(a);
    evio_blk_hw_trace_dbg("hw_start mapped bars\r\n");
    evio_blk_cfg_refresh(a);
    memcpy(&cmd, &a->cfg[4], 2);
    cmd |= 0x6;
    StorPortSetBusDataByOffset(a->StorExt, PCIConfiguration, a->Bus, a->Slot, &cmd, 4, 2);

    memset(&a->hal, 0, sizeof(a->hal));
    a->hal.ctx = a;
    a->hal.mmio_read8 = h_mmio_read8;
    a->hal.mmio_write8 = h_mmio_write8;
    a->hal.mmio_read16 = h_mmio_read16;
    a->hal.mmio_write16 = h_mmio_write16;
    a->hal.mmio_read32 = h_mmio_read32;
    a->hal.mmio_write32 = h_mmio_write32;
    a->hal.pci_read_config = h_pci_read_config;
    a->hal.pci_write_config = h_pci_write_config;
    a->hal.dma_alloc = h_dma_alloc;
    a->hal.dma_free = h_dma_free;
    a->hal.dma_sync_for_device = h_dma_sync;
    a->hal.dma_sync_for_cpu = h_dma_sync;
    a->hal.now_us = h_now_us;
    a->hal.delay_us = h_delay_us;
    a->hal.page_size = h_page_size;
    a->hal.log = h_log;

    evio_blk_hw_trace_dbg("hw_start map_bars done\r\n");
    a->virtio_inst = virtio_blk_alloc_inst();
    if (a->virtio_inst < 0) { evio_blk_hw_trace_dbg("hw_start alloc fail\r\n"); return STATUS_UNSUCCESSFUL; }
    evio_blk_hw_trace_dbg("hw_start init_pci...\r\n");
    rc = virtio_blk_init_pci_inst(a->virtio_inst, &a->hal, &a->barmap);
    if (rc != 0) {
        evio_blk_hw_trace_dbg("hw_start init_pci FAIL\r\n");
        virtio_blk_free_inst(a->virtio_inst);
        a->virtio_inst = -1;
        return STATUS_UNSUCCESSFUL;
    }
    evio_blk_hw_trace_dbg("hw_start init_pci ok\r\n");
    a->capacity_sectors = virtio_blk_capacity_inst(a->virtio_inst);
    a->sector_size = virtio_blk_block_size_inst(a->virtio_inst);
    if (a->sector_size == 0) a->sector_size = 512;
    a->ready = (a->capacity_sectors > 0);
    memset(a->vols, 0, sizeof(a->vols));
    if (a->ready) {
        a->vols[0].id = 0;
        a->vols[0].sectors = a->capacity_sectors;
        a->vols[0].present = 1;
    }
    g_evio_blk_adapter = a;
    evio_blk_hw_trace_dbg(a->ready ? "hw_start ready\r\n" : "hw_start NOT ready\r\n");
    return a->ready ? STATUS_SUCCESS : STATUS_UNSUCCESSFUL;
}

BOOLEAN evio_blk_hw_read_lun(PEVIO_BLK_ADAPTER a, UINT32 lun, UINT64 lba, PVOID buf, ULONG bytes)
{
    if (!a || !a->ready || !buf)
        return FALSE;
    if (lun != 0 && !evio_blk_hw_lun_present(a, lun, NULL, NULL))
        return FALSE;
    return virtio_blk_read_vol_inst(a->virtio_inst, lun, lba, (uint8_t *)buf, bytes) >= 0;
}

BOOLEAN evio_blk_hw_write_lun(PEVIO_BLK_ADAPTER a, UINT32 lun, UINT64 lba, PVOID buf, ULONG bytes)
{
    UINT8 ro = 0;
    if (!a || !a->ready || !buf)
        return FALSE;
    if (lun != 0) {
        if (!evio_blk_hw_lun_present(a, lun, NULL, &ro))
            return FALSE;
        if (ro)
            return FALSE;
    }
    return virtio_blk_write_vol_inst(a->virtio_inst, lun, lba, (const uint8_t *)buf, bytes) >= 0;
}

BOOLEAN evio_blk_hw_flush_lun(PEVIO_BLK_ADAPTER a, UINT32 lun)
{
    if (!a || !a->ready)
        return FALSE;
    if (lun != 0 && !evio_blk_hw_lun_present(a, lun, NULL, NULL))
        return FALSE;
    return virtio_blk_flush_vol_inst(a->virtio_inst, lun) >= 0;
}

VOID evio_blk_hw_stop(PEVIO_BLK_ADAPTER a)
{
    int i;
    if (g_evio_blk_adapter == a)
        g_evio_blk_adapter = NULL;
    if (a->virtio_inst >= 0) {
        virtio_blk_shutdown_inst(a->virtio_inst);
        virtio_blk_free_inst(a->virtio_inst);
        a->virtio_inst = -1;
    }
    for (i = 0; i < 6; i++) {
        if (a->bars[i]) {
            MmUnmapIoSpace(a->bars[i], a->bar_sizes[i]);
            a->bars[i] = NULL;
        }
    }
    a->ready = 0;
}

BOOLEAN evio_blk_hw_read(PEVIO_BLK_ADAPTER a, UINT64 lba, PVOID buf, ULONG bytes)
{
    ULONG done = 0;
    UCHAR *p = (UCHAR *)buf;
    UINT64 sector = lba;
    if (!a->ready || a->virtio_inst < 0) return FALSE;
    if (buf == NULL && bytes != 0) return FALSE;
    while (done < bytes) {
        ULONG chunk = bytes - done;
        int32_t rc;
        if (chunk > 32768) chunk = 32768;
        rc = virtio_blk_read_inst(a->virtio_inst, sector, p + done, chunk);
        if (rc < 0) return FALSE;
        done += (ULONG)rc;
        sector += (UINT64)rc / a->sector_size;
        if (rc == 0) break;
    }
    return done == bytes;
}

BOOLEAN evio_blk_hw_write(PEVIO_BLK_ADAPTER a, UINT64 lba, PVOID buf, ULONG bytes)
{
    ULONG done = 0;
    UCHAR *p = (UCHAR *)buf;
    UINT64 sector = lba;
    if (!a->ready || a->virtio_inst < 0) return FALSE;
    if (buf == NULL && bytes != 0) return FALSE;
    while (done < bytes) {
        ULONG chunk = bytes - done;
        int32_t rc;
        if (chunk > 32768) chunk = 32768;
        rc = virtio_blk_write_inst(a->virtio_inst, sector, p + done, chunk);
        if (rc < 0) return FALSE;
        done += (ULONG)rc;
        sector += (UINT64)rc / a->sector_size;
        if (rc == 0) break;
    }
    return done == bytes;
}

BOOLEAN evio_blk_hw_flush(PEVIO_BLK_ADAPTER a)
{
    if (!a->ready || a->virtio_inst < 0) return FALSE;
    return virtio_blk_flush_inst(a->virtio_inst) >= 0;
}
