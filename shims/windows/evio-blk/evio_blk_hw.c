/* evio_blk_hw.c - HalTable + BAR/DMA glue for evio_blk.sys (StorPort miniport). */
#include <ntddk.h>
#include <storport.h>

#include <stdint.h>
#include <stddef.h>
#include "evio_blk_hw.h"

static uint8_t h_mmio_read8(void *ctx, size_t a) { (void)ctx; return *(volatile uint8_t *)a; }
static void h_mmio_write8(void *ctx, size_t a, uint8_t v) { (void)ctx; *(volatile uint8_t *)a = v; }
static uint16_t h_mmio_read16(void *ctx, size_t a) { (void)ctx; return *(volatile uint16_t *)a; }
static void h_mmio_write16(void *ctx, size_t a, uint16_t v) { (void)ctx; *(volatile uint16_t *)a = v; }
static uint32_t h_mmio_read32(void *ctx, size_t a) { (void)ctx; return *(volatile uint32_t *)a; }
static void h_mmio_write32(void *ctx, size_t a, uint32_t v) { (void)ctx; *(volatile uint32_t *)a = v; }

/* StorPortGetBusData has no offset argument: refresh the 256-byte config snapshot. */
static void evio_blk_cfg_refresh(EVIO_BLK_ADAPTER *a)
{
    StorPortGetBusData(a->StorExt, PCIConfiguration, a->Bus, a->Slot, a->cfg, 256);
}

static uint32_t h_pci_read_config(void *ctx, uint16_t off, uint8_t len)
{
    EVIO_BLK_ADAPTER *a = (EVIO_BLK_ADAPTER *)ctx;
    uint32_t val = 0;
    if (len > 4) len = 4;
    if (off + len > 256) return 0;
    evio_blk_cfg_refresh(a);
    memcpy(&val, &a->cfg[off], len);
    return val;
}

static void h_pci_write_config(void *ctx, uint16_t off, uint8_t len, uint32_t val)
{
    EVIO_BLK_ADAPTER *a = (EVIO_BLK_ADAPTER *)ctx;
    if (len > 4) len = 4;
    StorPortSetBusDataByOffset(a->StorExt, PCIConfiguration, a->Bus, a->Slot, &val, off, len);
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

static void map_bars(EVIO_BLK_ADAPTER *a)
{
    int i;
    memset(&a->barmap, 0, sizeof(a->barmap));
    for (i = 0; i < 6; i++) {
        uint32_t lo = 0, hi = 0, mask_lo = 0, cmd = 0;
        uint64_t base, size, mask;
        UCHAR type;
        int is64;
        STOR_PHYSICAL_ADDRESS pa;
        PVOID va;

        evio_blk_cfg_refresh(a);
        memcpy(&lo, &a->cfg[0x10 + i * 4], 4);
        if (lo == 0 || lo == 0xffffffffu) continue;
        if (lo & 1) continue;
        type = (UCHAR)((lo >> 1) & 3);
        if (type == 1) continue;
        is64 = (type == 2);
        memcpy(&hi, &a->cfg[0x14 + i * 4], 4);
        base = (uint64_t)(lo & ~0xfu) | ((uint64_t)hi << 32);

        memcpy(&cmd, &a->cfg[4], 2);
        {
            uint32_t w = 0xffffffffu;
            StorPortSetBusDataByOffset(a->StorExt, PCIConfiguration, a->Bus, a->Slot, &w, 4, 2);
            StorPortSetBusDataByOffset(a->StorExt, PCIConfiguration, a->Bus, a->Slot, &w, (ULONG)(0x10 + i * 4), 4);
            if (is64)
                StorPortSetBusDataByOffset(a->StorExt, PCIConfiguration, a->Bus, a->Slot, &w, (ULONG)(0x14 + i * 4), 4);
            evio_blk_cfg_refresh(a);
            memcpy(&mask_lo, &a->cfg[0x10 + i * 4], 4);
            StorPortSetBusDataByOffset(a->StorExt, PCIConfiguration, a->Bus, a->Slot, &lo, (ULONG)(0x10 + i * 4), 4);
            if (is64)
                StorPortSetBusDataByOffset(a->StorExt, PCIConfiguration, a->Bus, a->Slot, &hi, (ULONG)(0x14 + i * 4), 4);
            StorPortSetBusDataByOffset(a->StorExt, PCIConfiguration, a->Bus, a->Slot, &cmd, 4, 2);
        }
        mask = (uint64_t)(mask_lo & ~0xfu);
        if (mask == 0 || (mask & 0xf) != 0) continue;
        size = (~mask) + 1;
        if (size < PAGE_SIZE || size > 0x10000000ULL) continue;

        pa.QuadPart = (LONGLONG)base;
        va = MmMapIoSpace(pa, (SIZE_T)size, MmNonCached);
        if (!va) continue;
        a->bars[i] = va;
        a->bar_sizes[i] = (ULONG)size;
        a->barmap.bases[i] = (size_t)va;
        if (is64 && i < 5) {
            a->bars[i + 1] = va;
            a->bar_sizes[i + 1] = (ULONG)size;
            a->barmap.bases[i + 1] = (size_t)va;
            i++;
        }
    }
}

NTSTATUS evio_blk_hw_start(PEVIO_BLK_ADAPTER a, PVOID stor_ext, ULONG bus, ULONG slot)
{
    uint16_t cmd = 0;
    int32_t rc;

    a->StorExt = stor_ext;
    a->Bus = bus;
    a->Slot = slot;
    a->virtio_inst = -1;

    map_bars(a);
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

    a->virtio_inst = virtio_blk_alloc_inst();
    if (a->virtio_inst < 0) return STATUS_UNSUCCESSFUL;
    rc = virtio_blk_init_pci_inst(a->virtio_inst, &a->hal, &a->barmap);
    if (rc != 0) {
        virtio_blk_free_inst(a->virtio_inst);
        a->virtio_inst = -1;
        return STATUS_UNSUCCESSFUL;
    }
    a->capacity_sectors = virtio_blk_capacity_inst(a->virtio_inst);
    a->sector_size = virtio_blk_block_size_inst(a->virtio_inst);
    if (a->sector_size == 0) a->sector_size = 512;
    a->ready = (a->capacity_sectors > 0);
    return a->ready ? STATUS_SUCCESS : STATUS_UNSUCCESSFUL;
}

VOID evio_blk_hw_stop(PEVIO_BLK_ADAPTER a)
{
    int i;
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
