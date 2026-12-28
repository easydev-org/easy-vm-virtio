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

/* NdisMGetBusData has no offset argument: it refreshes the whole 256-byte config space,
 * which is ~64 ECAM (MMCONFIG) MMIO exits in the guest kernel HAL. The Rust virtio-net core
 * re-probes the PCI capability list on every TX/RX (transport() -> VirtioPci::probe), so
 * refreshing per read caused thousands of VM exits per frame. The config space is static
 * for the adapter lifetime; writes are mirrored into the snapshot below. */
static uint32_t h_pci_read_config(void *ctx, uint16_t off, uint8_t len)
{
    PEVIO_NET_ADAPTER a = (PEVIO_NET_ADAPTER)ctx;
    uint32_t val = 0;
    if (len > 4) len = 4;
    if (off + len > 256) return 0;
    RtlCopyMemory(&val, &a->cfg[off], len);
    return val;
}

static void h_pci_write_config(void *ctx, uint16_t off, uint8_t len, uint32_t val)
{
    PEVIO_NET_ADAPTER a = (PEVIO_NET_ADAPTER)ctx;
    if (len > 4) len = 4;
    NdisMSetBusData(a->MiniportAdapterHandle, PCI_WHICHSPACE_CONFIG, off, &val, len);
    if (off + len <= 256)
        RtlCopyMemory(&a->cfg[off], &val, len);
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

/* Busy-wait on the performance counter (TSC) instead of KeStallExecutionProcessor, whose
 * HAL implementation polls the HPET main counter (one MMIO exit per read). */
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

static PEVIO_NET_ADAPTER g_evio_net_adapter;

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
    g_evio_net_adapter = a;
    evio_net_ctl_create(NULL);
    return STATUS_SUCCESS;
}

VOID evio_net_hw_stop(PEVIO_NET_ADAPTER a)
{
    int i;
    if (g_evio_net_adapter == a)
        g_evio_net_adapter = NULL;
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


/* ---- Phase H: evio-net PORT_ADD / PORT_REMOVE hotplug via NDIS ports ----
 *
 * The PCI function is a single stable virtio-net controller; hot-added ports are
 * OS-native NDIS ports on that miniport (allocated with NdisMAllocatePort and
 * activated/deactivated with NdisMNetPnPEvent). evcore.sys forwards the evio-channel
 * PORT_ADD/PORT_REMOVE control frames to \??\EvioNetCtl:
 *   IOCTL add    = CTL_CODE(FILE_DEVICE_UNKNOWN=0x22, 0x910, METHOD_BUFFERED, FILE_ANY_ACCESS)
 *   IOCTL remove = CTL_CODE(FILE_DEVICE_UNKNOWN, 0x911, ...)
 *   IOCTL list   = CTL_CODE(FILE_DEVICE_UNKNOWN, 0x912, ...)
 */

#define EVIO_NET_CTL_DEVICE_NAME   L"\\Device\\EvioNetCtl"
#define EVIO_NET_CTL_SYMLINK_NAME  L"\\??\\EvioNetCtl"
#define EVIO_NET_IOCTL_ADD     CTL_CODE(FILE_DEVICE_UNKNOWN, 0x910, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define EVIO_NET_IOCTL_REMOVE  CTL_CODE(FILE_DEVICE_UNKNOWN, 0x911, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define EVIO_NET_IOCTL_LIST    CTL_CODE(FILE_DEVICE_UNKNOWN, 0x912, METHOD_BUFFERED, FILE_ANY_ACCESS)

typedef struct _EVIO_NET_PORT_REQ {
    UINT32 port;
    UINT8 mac[6];
    UINT8 pad[2];
} EVIO_NET_PORT_REQ;

typedef struct _EVIO_NET_PORT_LIST {
    UINT32 count;
    UINT32 ports[EVIO_NET_MAX_PORTS];
    UINT8 macs[EVIO_NET_MAX_PORTS][8];
    UINT32 ndis[EVIO_NET_MAX_PORTS];
} EVIO_NET_PORT_LIST;

NTSTATUS IoCreateDriver(PUNICODE_STRING DriverName, PDRIVER_INITIALIZE InitializationRoutine);

static KMUTEX g_evio_net_port_mtx;
static int g_evio_net_port_mtx_init;
static int g_evio_net_ctl_created;

static void evio_net_port_lock_init(void)
{
    if (!g_evio_net_port_mtx_init) {
        KeInitializeMutex(&g_evio_net_port_mtx, 0);
        g_evio_net_port_mtx_init = 1;
    }
}

static void evio_net_port_lock(void)
{
    evio_net_port_lock_init();
    KeWaitForSingleObject(&g_evio_net_port_mtx, Executive, KernelMode, FALSE, NULL);
}

static void evio_net_port_unlock(void)
{
    KeReleaseMutex(&g_evio_net_port_mtx, FALSE);
}

PEVIO_NET_ADAPTER evio_net_hw_active(void) { return g_evio_net_adapter; }

PEVIO_NET_PORT evio_net_port_by_id(PEVIO_NET_ADAPTER a, UINT32 id)
{
    if (!a || id == 0 || id >= EVIO_NET_MAX_PORTS)
        return NULL;
    if (!a->ports[id].present)
        return NULL;
    return &a->ports[id];
}

/* Pick the hot-added port whose MAC matches the destination address of a received
 * frame; NULL means the frame belongs to the default port (0). */
PEVIO_NET_PORT evio_net_port_by_rx_mac(PEVIO_NET_ADAPTER a, const UCHAR *frame, ULONG len)
{
    UINT32 i;
    if (!a || len < 6)
        return NULL;
    for (i = 1; i < EVIO_NET_MAX_PORTS; i++) {
        PEVIO_NET_PORT p = &a->ports[i];
        if (p->present && p->active && RtlEqualMemory(p->mac, frame, 6))
            return p;
    }
    return NULL;
}

static int evio_net_ndis_activate(PEVIO_NET_ADAPTER a, PEVIO_NET_PORT p, UINT8 activate)
{
    NET_PNP_EVENT_NOTIFICATION n;
    NDIS_PORT port;
    NDIS_PORT_NUMBER num;
    NDIS_STATUS st;

    RtlZeroMemory(&n, sizeof(n));
    n.Header.Type = NDIS_OBJECT_TYPE_DEFAULT;
    n.Header.Revision = NET_PNP_EVENT_NOTIFICATION_REVISION_1;
    n.Header.Size = NDIS_SIZEOF_NET_PNP_EVENT_NOTIFICATION_REVISION_1;
    n.PortNumber = 0;
    if (activate) {
        RtlZeroMemory(&port, sizeof(port));
        port.Next = NULL;
        port.PortCharacteristics = p->chars;
        n.NetPnPEvent.NetEvent = NetEventPortActivation;
        n.NetPnPEvent.Buffer = &port;
        n.NetPnPEvent.BufferLength = sizeof(port);
    } else {
        num = p->chars.PortNumber;
        n.NetPnPEvent.NetEvent = NetEventPortDeactivation;
        n.NetPnPEvent.Buffer = &num;
        n.NetPnPEvent.BufferLength = sizeof(num);
    }
    st = NdisMNetPnPEvent(a->MiniportAdapterHandle, &n);
    return st == NDIS_STATUS_SUCCESS ? 0 : -5;
}

INT32 evio_net_port_add(PEVIO_NET_ADAPTER a, UINT32 id, const UCHAR *mac)
{
    PEVIO_NET_PORT p;
    NDIS_PORT_CHARACTERISTICS c;
    NDIS_STATUS st;
    INT32 rc = 0;

    if (!a || !a->ready)
        return -19;
    if (id == 0 || id >= EVIO_NET_MAX_PORTS || mac == NULL)
        return -22;
    if ((mac[0] | mac[1] | mac[2] | mac[3] | mac[4] | mac[5]) == 0)
        return -22;
    evio_net_port_lock();
    p = &a->ports[id];
    if (p->present) {
        evio_net_port_unlock();
        return -17;
    }
    RtlZeroMemory(&c, sizeof(c));
    c.Header.Type = NDIS_OBJECT_TYPE_PORT_CHARACTERISTICS;
    c.Header.Revision = NDIS_PORT_CHARACTERISTICS_REVISION_1;
    c.Header.Size = NDIS_SIZEOF_PORT_CHARACTERISTICS_REVISION_1;
    c.PortNumber = 0; /* NDIS assigns */
    c.Flags = NDIS_PORT_CHAR_USE_DEFAULT_AUTH_SETTINGS;
    c.Type = NdisPortTypeUndefined;
    c.MediaConnectState = MediaConnectStateConnected;
    c.XmitLinkSpeed = 1000000000ULL;
    c.RcvLinkSpeed = 1000000000ULL;
    c.Direction = NET_IF_DIRECTION_SENDRECEIVE;
    c.SendControlState = NdisPortControlStateControlled;
    c.RcvControlState = NdisPortControlStateControlled;
    c.SendAuthorizationState = NdisPortAuthorized;
    c.RcvAuthorizationState = NdisPortAuthorized;
    st = NdisMAllocatePort(a->MiniportAdapterHandle, &c);
    if (st != NDIS_STATUS_SUCCESS) {
        evio_net_port_unlock();
        return -12;
    }
    RtlZeroMemory(p, sizeof(*p));
    p->id = id;
    RtlCopyMemory(p->mac, mac, 6);
    p->chars = c;
    p->present = 1;
    p->active = 0;
    p->packet_filter = a->packet_filter ? a->packet_filter : 0;
    /* Activation is a PnP notification: must not hold our mutex across NDIS callbacks
     * that may re-enter the miniport (OID/send). */
    evio_net_port_unlock();
    rc = evio_net_ndis_activate(a, p, 1);
    evio_net_port_lock();
    if (rc == 0) {
        p->active = 1;
    } else {
        NdisMFreePort(a->MiniportAdapterHandle, p->chars.PortNumber);
        RtlZeroMemory(p, sizeof(*p));
    }
    evio_net_port_unlock();
    return rc;
}

INT32 evio_net_port_remove(PEVIO_NET_ADAPTER a, UINT32 id)
{
    PEVIO_NET_PORT p;
    INT32 rc = 0;

    if (!a || !a->ready)
        return -19;
    if (id == 0 || id >= EVIO_NET_MAX_PORTS)
        return -22;
    evio_net_port_lock();
    p = &a->ports[id];
    if (!p->present) {
        evio_net_port_unlock();
        return -2;
    }
    p->active = 0;
    evio_net_port_unlock();
    if (p->chars.PortNumber != 0)
        evio_net_ndis_activate(a, p, 0);
    NdisMFreePort(a->MiniportAdapterHandle, p->chars.PortNumber);
    evio_net_port_lock();
    RtlZeroMemory(p, sizeof(*p));
    evio_net_port_unlock();
    return rc;
}

VOID evio_net_port_free_all(PEVIO_NET_ADAPTER a)
{
    UINT32 i;
    if (!a)
        return;
    for (i = 1; i < EVIO_NET_MAX_PORTS; i++) {
        if (a->ports[i].present)
            evio_net_port_remove(a, i);
    }
}

static NTSTATUS NTAPI evio_net_ctl_dispatch(PDEVICE_OBJECT dev, PIRP irp)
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
        PEVIO_NET_ADAPTER a = g_evio_net_adapter;
        if (!a) {
            status = STATUS_DEVICE_NOT_READY;
        } else if (code == EVIO_NET_IOCTL_ADD && inlen >= sizeof(EVIO_NET_PORT_REQ) && buf) {
            EVIO_NET_PORT_REQ *r = (EVIO_NET_PORT_REQ *)buf;
            INT32 rc = evio_net_port_add(a, r->port, r->mac);
            status = rc == 0 ? STATUS_SUCCESS : STATUS_UNSUCCESSFUL;
            info = sizeof(EVIO_NET_PORT_REQ);
        } else if (code == EVIO_NET_IOCTL_REMOVE && inlen >= sizeof(EVIO_NET_PORT_REQ) && buf) {
            EVIO_NET_PORT_REQ *r = (EVIO_NET_PORT_REQ *)buf;
            INT32 rc = evio_net_port_remove(a, r->port);
            status = rc == 0 ? STATUS_SUCCESS : STATUS_UNSUCCESSFUL;
            info = sizeof(EVIO_NET_PORT_REQ);
        } else if (code == EVIO_NET_IOCTL_LIST && outlen >= sizeof(EVIO_NET_PORT_LIST) && buf) {
            EVIO_NET_PORT_LIST *l = (EVIO_NET_PORT_LIST *)buf;
            UINT32 i;
            RtlZeroMemory(l, sizeof(*l));
            evio_net_port_lock();
            for (i = 1; i < EVIO_NET_MAX_PORTS; i++) {
                if (a->ports[i].present) {
                    UINT32 n = l->count++;
                    l->ports[n] = a->ports[i].id;
                    RtlCopyMemory(l->macs[n], a->ports[i].mac, 6);
                    l->ndis[n] = a->ports[i].chars.PortNumber;
                }
            }
            evio_net_port_unlock();
            info = sizeof(EVIO_NET_PORT_LIST);
            status = STATUS_SUCCESS;
        }
    }
    irp->IoStatus.Status = status;
    irp->IoStatus.Information = info;
    IofCompleteRequest(irp, IO_NO_INCREMENT);
    return status;
}

static NTSTATUS NTAPI evio_net_ctl_driver_init(PDRIVER_OBJECT driver, PUNICODE_STRING regpath)
{
    UNICODE_STRING devname, symname;
    PDEVICE_OBJECT dev = NULL;
    NTSTATUS st;
    (void)regpath;

    RtlInitUnicodeString(&devname, EVIO_NET_CTL_DEVICE_NAME);
    RtlInitUnicodeString(&symname, EVIO_NET_CTL_SYMLINK_NAME);
    st = IoCreateDevice(driver, 0, &devname, FILE_DEVICE_UNKNOWN, 0, FALSE, &dev);
    if (!NT_SUCCESS(st))
        return st;
    dev->Flags |= DO_BUFFERED_IO;
    dev->Flags &= ~DO_DEVICE_INITIALIZING;
    driver->MajorFunction[IRP_MJ_CREATE] = evio_net_ctl_dispatch;
    driver->MajorFunction[IRP_MJ_CLOSE] = evio_net_ctl_dispatch;
    driver->MajorFunction[IRP_MJ_CLEANUP] = evio_net_ctl_dispatch;
    driver->MajorFunction[IRP_MJ_DEVICE_CONTROL] = evio_net_ctl_dispatch;
    st = IoCreateSymbolicLink(&symname, &devname);
    return STATUS_SUCCESS;
}

VOID evio_net_ctl_create(PVOID driver_obj)
{
    UNICODE_STRING drvname;
    (void)driver_obj;
    if (g_evio_net_ctl_created)
        return;
    g_evio_net_ctl_created = 1;
    RtlInitUnicodeString(&drvname, L"\\Driver\\EvioNetCtl");
    (VOID)IoCreateDriver(&drvname, evio_net_ctl_driver_init);
}
