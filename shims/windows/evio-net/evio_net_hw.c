/* evio_net_hw.c - HalTable + PCI/BAR/DMA glue for evio_net.sys (NDIS 6.x miniport). */
#include <ntddk.h>
#define NDIS_MINIPORT_DRIVER 1
#define NDIS630_MINIPORT 1
#define NDIS_WDM 1
#include <ndis.h>

#include <stdint.h>
#include <stddef.h>
#include "evio_net_hw.h"

static uint8_t h_mmio_read8(void *ctx, size_t a) { (void)ctx; return *(volatile uint8_t *)a; }
static void h_mmio_write8(void *ctx, size_t a, uint8_t v) { (void)ctx; *(volatile uint8_t *)a = v; }
static uint16_t h_mmio_read16(void *ctx, size_t a) { (void)ctx; return *(volatile uint16_t *)a; }
static void h_mmio_write16(void *ctx, size_t a, uint16_t v) { (void)ctx; *(volatile uint16_t *)a = v; }
static uint32_t h_mmio_read32(void *ctx, size_t a) { (void)ctx; return *(volatile uint32_t *)a; }
static void h_mmio_write32(void *ctx, size_t a, uint32_t v) { (void)ctx; *(volatile uint32_t *)a = v; }

static void evio_net_cfg_refresh(PEVIO_NET_ADAPTER a)
{
    ULONG got = NdisMGetBusData(a->MiniportAdapterHandle, PCI_WHICHSPACE_CONFIG, 0, a->cfg, 256);
    if (got < 256)
        RtlZeroMemory(a->cfg + got, 256 - got);
}

static uint32_t h_pci_read_config(void *ctx, uint16_t off, uint8_t len)
{
    PEVIO_NET_ADAPTER a = (PEVIO_NET_ADAPTER)ctx;
    uint32_t val = 0;
    if (len > 4) len = 4;
    if (off + len > 256) return 0;
    evio_net_cfg_refresh(a);
    RtlCopyMemory(&val, &a->cfg[off], len);
    return val;
}

static void h_pci_write_config(void *ctx, uint16_t off, uint8_t len, uint32_t val)
{
    PEVIO_NET_ADAPTER a = (PEVIO_NET_ADAPTER)ctx;
    if (len > 4) len = 4;
    NdisMSetBusData(a->MiniportAdapterHandle, PCI_WHICHSPACE_CONFIG, off, &val, len);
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

static void map_bars(PEVIO_NET_ADAPTER a)
{
    int i;
    RtlZeroMemory(&a->barmap, sizeof(a->barmap));
    for (i = 0; i < 6; i++) {
        uint32_t lo = 0, hi = 0;
        uint64_t base, size;
        UCHAR type;
        int is64;
        PHYSICAL_ADDRESS pa;
        PVOID va;

        evio_net_cfg_refresh(a);
        RtlCopyMemory(&lo, &a->cfg[0x10 + i * 4], 4);
        if (lo & 1)
            continue; /* I/O BAR */
        type = (UCHAR)((lo >> 1) & 3);
        if (type == 1)
            continue;
        is64 = (type == 2);
        base = (uint64_t)(lo & ~0xfu);
        if (is64 && i < 5) {
            RtlCopyMemory(&hi, &a->cfg[0x14 + i * 4], 4);
            base |= ((uint64_t)hi << 32);
        }
        /* Modern windows live on BAR0 (modern) or BAR1 (transitional, BAR0=legacy I/O);
         * the 0x4000 window holds COMMON/NOTIFY/ISR/DEVICE_CFG. Avoid BAR-size probing. */
        {
            uint32_t b0 = 0;
            RtlCopyMemory(&b0, &a->cfg[0x10], 4);
            size = ((i == 0 && !(b0 & 1)) || (i == 1 && (b0 & 1)) || i == 4) ? 0x4000 : 0x1000;
        }
        if (base == 0) {
            uint64_t win = 0xfd000000ULL + (uint64_t)(i + 1) * 0x40000ULL;
            uint32_t wlo = (uint32_t)(win & 0xffffffffu) | (lo & 0xfu);
            uint16_t cmd = 0;
            NdisMSetBusData(a->MiniportAdapterHandle, PCI_WHICHSPACE_CONFIG, 0x10 + i * 4, &wlo, 4);
            if (is64 && i < 5) {
                uint32_t whi = (uint32_t)(win >> 32);
                NdisMSetBusData(a->MiniportAdapterHandle, PCI_WHICHSPACE_CONFIG, 0x14 + i * 4, &whi, 4);
            }
            evio_net_cfg_refresh(a);
            RtlCopyMemory(&cmd, &a->cfg[4], 2);
            cmd |= 0x2;
            NdisMSetBusData(a->MiniportAdapterHandle, PCI_WHICHSPACE_CONFIG, 4, &cmd, 2);
            base = win;
        }
        pa.QuadPart = (LONGLONG)base;
        va = MmMapIoSpace(pa, (SIZE_T)size, MmNonCached);
        if (!va)
            continue;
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

NTSTATUS evio_net_hw_start(PEVIO_NET_ADAPTER a, NDIS_HANDLE adapter_handle)
{
    uint16_t cmd = 0;
    int32_t rc;

    a->MiniportAdapterHandle = adapter_handle;
    a->net_inst = -1;

    evio_net_cfg_refresh(a);
    map_bars(a);
    evio_net_cfg_refresh(a);
    RtlCopyMemory(&cmd, &a->cfg[4], 2);
    cmd |= 0x6;
    NdisMSetBusData(a->MiniportAdapterHandle, PCI_WHICHSPACE_CONFIG, 4, &cmd, 2);

    RtlZeroMemory(&a->hal, sizeof(a->hal));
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

    a->net_inst = virtio_net_alloc_inst();
    if (a->net_inst < 0) return STATUS_UNSUCCESSFUL;
    rc = virtio_net_init_pci_inst(a->net_inst, &a->hal, &a->barmap);
    if (rc != 0) {
        virtio_net_free_inst(a->net_inst);
        a->net_inst = -1;
        return STATUS_UNSUCCESSFUL;
    }
    RtlZeroMemory(a->mac, sizeof(a->mac));
    virtio_net_mac_inst(a->net_inst, a->mac);
    a->link_up = virtio_net_link_up_inst(a->net_inst) != 0;
    a->ready = 1;
    return STATUS_SUCCESS;
}

VOID evio_net_hw_stop(PEVIO_NET_ADAPTER a)
{
    int i;
    if (a->net_inst >= 0) {
        virtio_net_shutdown_inst(a->net_inst);
        virtio_net_free_inst(a->net_inst);
        a->net_inst = -1;
    }
    for (i = 0; i < 6; i++) {
        if (a->bars[i]) {
            MmUnmapIoSpace(a->bars[i], a->bar_sizes[i]);
            a->bars[i] = NULL;
        }
    }
    a->ready = 0;
}

int evio_net_hw_tx(PEVIO_NET_ADAPTER a, const UCHAR *frame, ULONG len)
{
    int rc;
    if (!a->ready || a->net_inst < 0 || frame == NULL || len == 0) return -1;
    rc = virtio_net_tx_inst(a->net_inst, frame, len);
    if (rc > 0) {
        InterlockedIncrement(&a->tx_frames);
        InterlockedAdd(&a->tx_bytes, rc);
    } else {
        InterlockedIncrement(&a->tx_errors);
    }
    return rc;
}

int evio_net_hw_rx(PEVIO_NET_ADAPTER a, UCHAR *buf, ULONG cap)
{
    int rc;
    if (!a->ready || a->net_inst < 0 || buf == NULL || cap == 0) return -1;
    rc = virtio_net_rx_inst(a->net_inst, buf, cap);
    if (rc > 0) {
        InterlockedIncrement(&a->rx_frames);
        InterlockedAdd(&a->rx_bytes, rc);
    } else if (rc < 0) {
        InterlockedIncrement(&a->rx_errors);
    }
    return rc;
}
