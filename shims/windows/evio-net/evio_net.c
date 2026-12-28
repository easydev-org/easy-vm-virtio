/* evio_net.c - Windows NDIS 6.x miniport for the virtio-net PCI function (1af4:1041
 * modern, or transitional 1af4:1000), driving the shared Rust virtio-net core.
 *
 * The miniport is polled: MiniportInitializeEx brings up the virtio device, and an
 * NDIS timer drains received frames into NBLs and indicates them to NDIS. TX copies
 * each NBL's payload into one Ethernet frame and hands it to virtio_net_tx.
 */
#include <ntddk.h>
#define NDIS_MINIPORT_DRIVER 1
#define NDIS630_MINIPORT 1
#define NDIS_WDM 1
#include <ndis.h>

#include <stdint.h>
#include <stddef.h>

#include "evio_net_hw.h"

#define EVIO_NET_VENDOR_ID 0x1AF4
#define EVIO_NET_DEVICE_MODERN 0x1041
#define EVIO_NET_DEVICE_TRANSITIONAL 0x1000

static const ULONG evio_net_supported_oids[] = {
    OID_GEN_SUPPORTED_LIST,
    OID_GEN_HARDWARE_STATUS,
    OID_GEN_MEDIA_SUPPORTED,
    OID_GEN_MEDIA_IN_USE,
    OID_GEN_MAXIMUM_LOOKAHEAD,
    OID_GEN_MAXIMUM_FRAME_SIZE,
    OID_GEN_MAXIMUM_TOTAL_SIZE,
    OID_GEN_TRANSMIT_BLOCK_SIZE,
    OID_GEN_RECEIVE_BLOCK_SIZE,
    OID_GEN_VENDOR_ID,
    OID_GEN_VENDOR_DESCRIPTION,
    OID_GEN_CURRENT_LOOKAHEAD,
    OID_GEN_CURRENT_PACKET_FILTER,
    OID_GEN_DRIVER_VERSION,
    OID_GEN_MAC_OPTIONS,
    OID_GEN_MEDIA_CONNECT_STATUS,
    OID_GEN_VENDOR_DRIVER_VERSION,
    OID_GEN_PHYSICAL_MEDIUM,
    OID_GEN_STATISTICS,
    OID_GEN_TRANSMIT_QUEUE_LENGTH,
    OID_GEN_INIT_TIME_MS,
    OID_GEN_XMIT_OK,
    OID_GEN_RCV_OK,
    OID_GEN_XMIT_ERROR,
    OID_GEN_RCV_ERROR,
    OID_GEN_RCV_NO_BUFFER,
    OID_802_3_PERMANENT_ADDRESS,
    OID_802_3_CURRENT_ADDRESS,
    OID_802_3_MULTICAST_LIST,
    OID_802_3_MAXIMUM_LIST_SIZE,
    OID_802_3_RCV_ERROR_ALIGNMENT,
    OID_802_3_XMIT_ONE_COLLISION,
    OID_802_3_XMIT_MORE_COLLISIONS,
    OID_802_3_XMIT_DEFERRED,
    OID_802_3_XMIT_MAX_COLLISIONS,
    OID_802_3_RCV_OVERRUN,
    OID_802_3_XMIT_UNDERRUN,
    OID_802_3_XMIT_HEARTBEAT_FAILURE,
    OID_802_3_XMIT_TIMES_CRS_LOST,
    OID_802_3_XMIT_LATE_COLLISIONS,
    OID_PNP_CAPABILITIES,
    OID_PNP_SET_POWER,
    OID_PNP_QUERY_POWER,
};

static NDIS_STATUS
evio_net_query(PEVIO_NET_ADAPTER a, PNDIS_OID_REQUEST req)
{
    NDIS_OID oid = req->DATA.QUERY_INFORMATION.Oid;
    PEVIO_NET_PORT port = req->PortNumber ? evio_net_port_by_id(a, req->PortNumber) : NULL;
    PVOID buf = req->DATA.QUERY_INFORMATION.InformationBuffer;
    UINT cap = req->DATA.QUERY_INFORMATION.InformationBufferLength;
    UINT out = 0;
    NDIS_STATUS st = NDIS_STATUS_SUCCESS;
    ULONG v32 = 0;
    USHORT v16 = 0;

    (void)a;
    switch (oid) {
    case OID_GEN_SUPPORTED_LIST:
        if (cap < sizeof(evio_net_supported_oids)) {
            req->DATA.QUERY_INFORMATION.BytesNeeded = sizeof(evio_net_supported_oids);
            return NDIS_STATUS_BUFFER_TOO_SHORT;
        }
        RtlCopyMemory(buf, evio_net_supported_oids, sizeof(evio_net_supported_oids));
        out = sizeof(evio_net_supported_oids);
        break;
    case OID_GEN_HARDWARE_STATUS:
        v32 = NdisHardwareStatusReady;
        goto u32;
    case OID_GEN_MEDIA_SUPPORTED:
    case OID_GEN_MEDIA_IN_USE:
        v32 = NdisMedium802_3;
        goto u32;
    case OID_GEN_MAXIMUM_LOOKAHEAD:
    case OID_GEN_MAXIMUM_FRAME_SIZE:
        v32 = 1500;
        goto u32;
    case OID_GEN_MAXIMUM_TOTAL_SIZE:
    case OID_GEN_TRANSMIT_BLOCK_SIZE:
    case OID_GEN_RECEIVE_BLOCK_SIZE:
        v32 = 1514;
        goto u32;
    case OID_GEN_VENDOR_ID:
        v32 = 0x1AF4;
        goto u32;
    case OID_GEN_VENDOR_DESCRIPTION: {
        static const char desc[] = "Easy Hypervisor evio-net";
        UINT n = sizeof(desc);
        if (cap < n) { req->DATA.QUERY_INFORMATION.BytesNeeded = n; return NDIS_STATUS_BUFFER_TOO_SHORT; }
        RtlCopyMemory(buf, desc, n);
        out = n;
        break;
    }
    case OID_GEN_CURRENT_LOOKAHEAD:
        v32 = 1500;
        goto u32;
    case OID_GEN_CURRENT_PACKET_FILTER:
        v32 = port ? (ULONG)port->packet_filter : a->packet_filter;
        goto u32;
    case OID_GEN_DRIVER_VERSION:
        v16 = 0x0100; /* NDIS 6.0 */
        if (cap < sizeof(v16)) { req->DATA.QUERY_INFORMATION.BytesNeeded = sizeof(v16); return NDIS_STATUS_BUFFER_TOO_SHORT; }
        RtlCopyMemory(buf, &v16, sizeof(v16));
        out = sizeof(v16);
        break;
    case OID_GEN_MAC_OPTIONS:
        v32 = NDIS_MAC_OPTION_COPY_LOOKAHEAD_DATA | NDIS_MAC_OPTION_TRANSFERS_NOT_PEND;
        goto u32;
    case OID_GEN_MEDIA_CONNECT_STATUS:
        if (port)
            v32 = port->active ? NdisMediaStateConnected : NdisMediaStateDisconnected;
        else
            v32 = a->link_up ? NdisMediaStateConnected : NdisMediaStateDisconnected;
        goto u32;
    case OID_GEN_VENDOR_DRIVER_VERSION:
        v32 = 0x00010000;
        goto u32;
    case OID_GEN_PHYSICAL_MEDIUM:
        v32 = NdisPhysicalMedium802_3;
        goto u32;
    case OID_GEN_STATISTICS: {
        NDIS_STATISTICS_INFO si;
        RtlZeroMemory(&si, sizeof(si));
        si.Header.Type = NDIS_OBJECT_TYPE_DEFAULT;
        si.Header.Revision = NDIS_STATISTICS_INFO_REVISION_1;
        si.Header.Size = NDIS_SIZEOF_STATISTICS_INFO_REVISION_1;
        si.SupportedStatistics =
            NDIS_STATISTICS_XMIT_OK_SUPPORTED | NDIS_STATISTICS_RCV_OK_SUPPORTED |
            NDIS_STATISTICS_XMIT_ERROR_SUPPORTED | NDIS_STATISTICS_RCV_ERROR_SUPPORTED |
            NDIS_STATISTICS_DIRECTED_BYTES_XMIT_SUPPORTED | NDIS_STATISTICS_DIRECTED_FRAMES_XMIT_SUPPORTED |
            NDIS_STATISTICS_DIRECTED_BYTES_RCV_SUPPORTED | NDIS_STATISTICS_DIRECTED_FRAMES_RCV_SUPPORTED |
            NDIS_STATISTICS_RCV_NO_BUFFER_SUPPORTED;
        if (port) {
            si.ifHCInOctets = (ULONG64)port->rx_bytes;
            si.ifHCInUcastPkts = (ULONG64)port->rx_frames;
        } else {
            si.ifHCOutOctets = (ULONG64)a->tx_bytes;
            si.ifHCOutUcastPkts = (ULONG64)a->tx_frames;
            si.ifHCInOctets = (ULONG64)a->rx_bytes;
            si.ifHCInUcastPkts = (ULONG64)a->rx_frames;
        }
        si.ifOutErrors = (ULONG64)a->tx_errors;
        si.ifInErrors = (ULONG64)a->rx_errors;
        if (cap < sizeof(si)) { req->DATA.QUERY_INFORMATION.BytesNeeded = sizeof(si); return NDIS_STATUS_BUFFER_TOO_SHORT; }
        RtlCopyMemory(buf, &si, sizeof(si));
        out = sizeof(si);
        break;
    }
    case OID_GEN_TRANSMIT_QUEUE_LENGTH:
        v32 = 0;
        goto u32;
    case OID_GEN_INIT_TIME_MS:
        v32 = 0;
        goto u32;
    case OID_GEN_XMIT_OK:
        v32 = (ULONG)a->tx_frames;
        goto u32;
    case OID_GEN_RCV_OK:
        v32 = (ULONG)a->rx_frames;
        goto u32;
    case OID_GEN_XMIT_ERROR:
        v32 = (ULONG)a->tx_errors;
        goto u32;
    case OID_GEN_RCV_ERROR:
    case OID_GEN_RCV_NO_BUFFER:
        v32 = (ULONG)a->rx_errors;
        goto u32;
    case OID_802_3_PERMANENT_ADDRESS:
    case OID_802_3_CURRENT_ADDRESS:
        if (cap < 6) { req->DATA.QUERY_INFORMATION.BytesNeeded = 6; return NDIS_STATUS_BUFFER_TOO_SHORT; }
        RtlCopyMemory(buf, port ? port->mac : a->mac, 6);
        out = 6;
        break;
    case OID_802_3_MAXIMUM_LIST_SIZE:
        v32 = 32;
        goto u32;
    case OID_802_3_MULTICAST_LIST:
        out = 0;
        break;
    case OID_802_3_RCV_ERROR_ALIGNMENT:
    case OID_802_3_XMIT_ONE_COLLISION:
    case OID_802_3_XMIT_MORE_COLLISIONS:
    case OID_802_3_XMIT_DEFERRED:
    case OID_802_3_XMIT_MAX_COLLISIONS:
    case OID_802_3_RCV_OVERRUN:
    case OID_802_3_XMIT_UNDERRUN:
    case OID_802_3_XMIT_HEARTBEAT_FAILURE:
    case OID_802_3_XMIT_TIMES_CRS_LOST:
    case OID_802_3_XMIT_LATE_COLLISIONS:
        v32 = 0;
        goto u32;
    case OID_PNP_CAPABILITIES:
        /* Device-level power capabilities (NDIS_PNP_CAPABILITIES with 0 flags). */
        if (cap < sizeof(NDIS_PNP_CAPABILITIES)) {
            req->DATA.QUERY_INFORMATION.BytesNeeded = sizeof(NDIS_PNP_CAPABILITIES);
            return NDIS_STATUS_BUFFER_TOO_SHORT;
        } else {
            NDIS_PNP_CAPABILITIES caps;
            RtlZeroMemory(&caps, sizeof(caps));
            caps.Flags = 0;
            RtlCopyMemory(buf, &caps, sizeof(caps));
            out = sizeof(caps);
        }
        break;
    default:
        st = NDIS_STATUS_NOT_SUPPORTED;
        break;
    }

    req->DATA.QUERY_INFORMATION.BytesWritten = out;
    return st;

u32:
    if (cap < sizeof(v32)) {
        req->DATA.QUERY_INFORMATION.BytesNeeded = sizeof(v32);
        return NDIS_STATUS_BUFFER_TOO_SHORT;
    }
    RtlCopyMemory(buf, &v32, sizeof(v32));
    req->DATA.QUERY_INFORMATION.BytesWritten = sizeof(v32);
    return NDIS_STATUS_SUCCESS;
}

static NDIS_STATUS
evio_net_set(PEVIO_NET_ADAPTER a, PNDIS_OID_REQUEST req)
{
    NDIS_OID oid = req->DATA.SET_INFORMATION.Oid;
    PEVIO_NET_PORT port = req->PortNumber ? evio_net_port_by_id(a, req->PortNumber) : NULL;
    switch (oid) {
    case OID_GEN_CURRENT_PACKET_FILTER: {
        ULONG f = 0;
        if (req->DATA.SET_INFORMATION.InformationBufferLength >= sizeof(ULONG))
            RtlCopyMemory(&f, req->DATA.SET_INFORMATION.InformationBuffer, sizeof(ULONG));
        if (port)
            port->packet_filter = f;
        else
            a->packet_filter = f;
        req->DATA.SET_INFORMATION.BytesRead = req->DATA.SET_INFORMATION.InformationBufferLength;
        return NDIS_STATUS_SUCCESS;
    }
    case OID_802_3_MULTICAST_LIST:
    case OID_GEN_CURRENT_LOOKAHEAD:
    case OID_802_3_CURRENT_ADDRESS:
    case OID_PNP_SET_POWER:
        req->DATA.SET_INFORMATION.BytesRead = req->DATA.SET_INFORMATION.InformationBufferLength;
        return NDIS_STATUS_SUCCESS;
    default:
        return NDIS_STATUS_NOT_SUPPORTED;
    }
}

static VOID
evio_net_return_nbls(PEVIO_NET_ADAPTER a, PNET_BUFFER_LIST nbl, ULONG flags)
{
    (void)a;
    (void)flags;
    while (nbl != NULL) {
        PNET_BUFFER_LIST next = nbl->Next;
        nbl->Next = NULL;
        NdisFreeNetBufferList(nbl);
        nbl = next;
    }
}

static VOID evio_net_tx_drain(PEVIO_NET_ADAPTER a);
static VOID evio_net_poll_once(PEVIO_NET_ADAPTER a)
{
    UCHAR frame[2048];
    int n;

    for (;;) {
        PNET_BUFFER_LIST nbl;
        PMDL mdl;
        UCHAR *buf;

        n = evio_net_hw_rx(a, frame, sizeof(frame));
        if (n <= 0)
            break;
        if (n < 14)
            continue;
        {
            PEVIO_NET_PORT p = evio_net_port_by_rx_mac(a, frame, (ULONG)n);
            NDIS_PORT_NUMBER pn = NDIS_DEFAULT_PORT_NUMBER;
            ULONG filter = a->packet_filter;
            if (p != NULL) {
                pn = p->chars.PortNumber;
                filter = (ULONG)p->packet_filter;
            }
            if (filter == 0)
                continue;
            buf = NULL;
            if (NdisAllocateMemoryWithTag((PVOID *)&buf, 2048, 'tvnE') != NDIS_STATUS_SUCCESS || buf == NULL)
                break;
            RtlCopyMemory(buf, frame, (size_t)n);
            mdl = NdisAllocateMdl(a->MiniportAdapterHandle, buf, (ULONG)n);
            if (mdl == NULL) {
                NdisFreeMemoryWithTag(buf, 'tvnE');
                break;
            }
            nbl = NdisAllocateNetBufferAndNetBufferList(a->RecvNblPool, 0, 0, mdl, 0, (SIZE_T)n);
            if (nbl == NULL) {
                NdisFreeMdl(mdl);
                NdisFreeMemoryWithTag(buf, 'tvnE');
                break;
            }
            nbl->SourceHandle = a->MiniportAdapterHandle;
            nbl->Status = NDIS_STATUS_SUCCESS;
            if (p != NULL) {
                InterlockedIncrement(&p->rx_frames);
                InterlockedAdd(&p->rx_bytes, n);
            }
            NdisMIndicateReceiveNetBufferLists(a->MiniportAdapterHandle, nbl, pn, 1, 0);
        }
    }
}

static VOID
evio_net_poll_thread(PVOID ctx)
{
    PEVIO_NET_ADAPTER a = (PEVIO_NET_ADAPTER)ctx;
    LARGE_INTEGER due;

    due.QuadPart = -1000000LL; /* 100 ms: let NDIS finish Initialize */
    KeDelayExecutionThread(KernelMode, FALSE, &due);
    for (;;) {
        if (InterlockedCompareExchange(&a->stop_poll, 1, 1) == 1)
            break;
        if (a->ready) {
            evio_net_tx_drain(a);
            evio_net_poll_once(a);
        }
        due.QuadPart = -100000LL; /* 10 ms */
        KeDelayExecutionThread(KernelMode, FALSE, &due);
    }
    PsTerminateSystemThread(STATUS_SUCCESS);
}

/* ---- send path ---- */

static VOID
evio_net_send_nbls(NDIS_HANDLE ctx, PNET_BUFFER_LIST nbl, NDIS_PORT_NUMBER port, ULONG flags)
{
    PEVIO_NET_ADAPTER a = (PEVIO_NET_ADAPTER)ctx;
    PNET_BUFFER_LIST cur;
    (void)port;
    (void)flags;

    for (cur = nbl; cur != NULL; cur = cur->Next) {
        UCHAR frame[2048];
        PVOID data;
        ULONG len;
        LONG tail, next;

        cur->Status = NDIS_STATUS_SUCCESS;
        if (cur->FirstNetBuffer != NULL) {
            len = (ULONG)cur->FirstNetBuffer->DataLength;
            if (len > 0 && len <= sizeof(frame)) {
                data = NdisGetDataBuffer(cur->FirstNetBuffer, len, frame, 1, 0);
                if (data == NULL)
                    data = frame;
                tail = a->txq_tail;
                next = (tail + 1) & 15;
                if (next != a->txq_head) {
                    RtlCopyMemory(a->txq[tail], data, len);
                    a->txq_len[tail] = len;
                    InterlockedExchange(&a->txq_tail, next);
                } else {
                    cur->Status = NDIS_STATUS_FAILURE;
                }
            }
        }
    }
    NdisMSendNetBufferListsComplete(a->MiniportAdapterHandle, nbl, 0);
}

static VOID evio_net_tx_drain(PEVIO_NET_ADAPTER a)
{
    while (a->txq_head != a->txq_tail) {
        LONG head = a->txq_head;
        evio_net_hw_tx(a, a->txq[head], a->txq_len[head]);
        InterlockedExchange(&a->txq_head, (head + 1) & 15);
    }
}

static VOID
evio_net_return_send(NDIS_HANDLE ctx, PNET_BUFFER_LIST nbl, ULONG flags)
{
    (void)ctx;
    (void)flags;
    /* Receive NBLs indicated with flags 0 come back here; free MDL + storage + NBL. */
    while (nbl != NULL) {
        PNET_BUFFER_LIST next = nbl->Next;
        PMDL mdl = nbl->FirstNetBuffer ? nbl->FirstNetBuffer->MdlChain : NULL;
        nbl->Next = NULL;
        if (mdl != NULL) {
            PVOID va = MmGetMdlVirtualAddress(mdl);
            NdisFreeMdl(mdl);
            NdisFreeMemoryWithTag(va, 'tvnE');
        }
        NdisFreeNetBufferList(nbl);
        nbl = next;
    }
}

static VOID
evio_net_cancel_send(NDIS_HANDLE ctx, PVOID cancel_id)
{
    (void)ctx;
    (void)cancel_id;
}

/* ---- miniport lifecycle ---- */


static NDIS_STATUS
evio_net_initialize(NDIS_HANDLE miniport, NDIS_HANDLE wrapper, PNDIS_MINIPORT_INIT_PARAMETERS init)
{
    PEVIO_NET_ADAPTER a;
    NDIS_MINIPORT_ADAPTER_REGISTRATION_ATTRIBUTES it_reg;
    NDIS_MINIPORT_ADAPTER_GENERAL_ATTRIBUTES it_gen;
    NET_BUFFER_LIST_POOL_PARAMETERS pool;
    NDIS_STATUS st;
    (void)wrapper;
    (void)init;

    st = NdisAllocateMemoryWithTag((PVOID *)&a, sizeof(*a), 'tvnE');
    if (st != NDIS_STATUS_SUCCESS || a == NULL)
        return NDIS_STATUS_RESOURCES;
    RtlZeroMemory(a, sizeof(*a));
    a->MiniportAdapterHandle = miniport;
    a->net_inst = -1;

    RtlZeroMemory(&it_reg, sizeof(it_reg));
    it_reg.Header.Type = NDIS_OBJECT_TYPE_MINIPORT_ADAPTER_REGISTRATION_ATTRIBUTES;
    it_reg.Header.Revision = NDIS_MINIPORT_ADAPTER_REGISTRATION_ATTRIBUTES_REVISION_1;
    it_reg.Header.Size = NDIS_SIZEOF_MINIPORT_ADAPTER_REGISTRATION_ATTRIBUTES_REVISION_1;
    it_reg.MiniportAdapterContext = a;
    it_reg.AttributeFlags = NDIS_MINIPORT_ATTRIBUTES_HARDWARE_DEVICE | NDIS_MINIPORT_ATTRIBUTES_NDIS_WDM;
    it_reg.CheckForHangTimeInSeconds = 0;
    it_reg.InterfaceType = NdisInterfacePci;
    st = NdisMSetMiniportAttributes(miniport, (PNDIS_MINIPORT_ADAPTER_ATTRIBUTES)&it_reg);
    if (st != NDIS_STATUS_SUCCESS) {
        return st;
    }

    RtlZeroMemory(&pool, sizeof(pool));
    pool.Header.Type = NDIS_OBJECT_TYPE_DEFAULT;
    pool.Header.Revision = NET_BUFFER_LIST_POOL_PARAMETERS_REVISION_1;
    pool.Header.Size = NDIS_SIZEOF_NET_BUFFER_LIST_POOL_PARAMETERS_REVISION_1;
    pool.ProtocolId = NDIS_PROTOCOL_ID_DEFAULT;
    pool.fAllocateNetBuffer = TRUE;
    pool.ContextSize = 0;
    pool.PoolTag = 'tvnE';
    pool.DataSize = 0;
    a->RecvNblPool = NdisAllocateNetBufferListPool(miniport, &pool);
    if (a->RecvNblPool == NULL)
        return NDIS_STATUS_RESOURCES;

    if (evio_net_hw_start(a, miniport) != STATUS_SUCCESS) {
        NdisFreeNetBufferListPool(a->RecvNblPool);
        a->RecvNblPool = NULL;
        return NDIS_STATUS_FAILURE;
    }

    RtlZeroMemory(&it_gen, sizeof(it_gen));
    it_gen.Header.Type = NDIS_OBJECT_TYPE_MINIPORT_ADAPTER_GENERAL_ATTRIBUTES;
    it_gen.Header.Revision = NDIS_MINIPORT_ADAPTER_GENERAL_ATTRIBUTES_REVISION_1;
    it_gen.Header.Size = NDIS_SIZEOF_MINIPORT_ADAPTER_GENERAL_ATTRIBUTES_REVISION_1;
    it_gen.Flags = 0;
    it_gen.MediaType = NdisMedium802_3;
    it_gen.PhysicalMediumType = NdisPhysicalMedium802_3;
    it_gen.MtuSize = 1500;
    it_gen.MaxXmitLinkSpeed = 1000000000ULL;
    it_gen.XmitLinkSpeed = 1000000000ULL;
    it_gen.MaxRcvLinkSpeed = 1000000000ULL;
    it_gen.RcvLinkSpeed = 1000000000ULL;
    it_gen.MediaConnectState = a->link_up ? MediaConnectStateConnected : MediaConnectStateDisconnected;
    it_gen.MediaDuplexState = MediaDuplexStateFull;
    it_gen.LookaheadSize = 1500;
    it_gen.MacOptions = NDIS_MAC_OPTION_COPY_LOOKAHEAD_DATA | NDIS_MAC_OPTION_TRANSFERS_NOT_PEND;
    it_gen.SupportedPacketFilters = NDIS_PACKET_TYPE_DIRECTED | NDIS_PACKET_TYPE_MULTICAST |
                                     NDIS_PACKET_TYPE_BROADCAST | NDIS_PACKET_TYPE_ALL_MULTICAST |
                                     NDIS_PACKET_TYPE_PROMISCUOUS;
    it_gen.MaxMulticastListSize = 32;
    it_gen.MacAddressLength = 6;
    it_gen.AccessType = NET_IF_ACCESS_BROADCAST;
    it_gen.DirectionType = NET_IF_DIRECTION_SENDRECEIVE;
    it_gen.ConnectionType = NET_IF_CONNECTION_DEDICATED;
    it_gen.IfType = IF_TYPE_ETHERNET_CSMACD;
    it_gen.IfConnectorPresent = FALSE;
    it_gen.SupportedStatistics = NDIS_STATISTICS_XMIT_OK_SUPPORTED | NDIS_STATISTICS_RCV_OK_SUPPORTED |
        NDIS_STATISTICS_XMIT_ERROR_SUPPORTED | NDIS_STATISTICS_RCV_ERROR_SUPPORTED;
    it_gen.AutoNegotiationFlags = 0xFFFFFFFF;
    RtlCopyMemory(it_gen.CurrentMacAddress, a->mac, 6);
    RtlCopyMemory(it_gen.PermanentMacAddress, a->mac, 6);
    st = NdisMSetMiniportAttributes(miniport, (PNDIS_MINIPORT_ADAPTER_ATTRIBUTES)&it_gen);
    if (st != NDIS_STATUS_SUCCESS) {
        NdisFreeNetBufferListPool(a->RecvNblPool);
        a->RecvNblPool = NULL;
        return st;
    }

    {
        HANDLE th = NULL;
        OBJECT_ATTRIBUTES oa;
        InitializeObjectAttributes(&oa, NULL, OBJ_KERNEL_HANDLE, NULL, NULL);
        a->stop_poll = 0;
        st = PsCreateSystemThread(&th, THREAD_ALL_ACCESS, &oa, NULL, NULL,
                                  (PKSTART_ROUTINE)evio_net_poll_thread, a);
        if (NT_SUCCESS(st)) {
            ObReferenceObjectByHandle(th, THREAD_ALL_ACCESS, NULL, KernelMode, &a->poll_thread, NULL);
            ZwClose(th);
            a->poll_thread_started = TRUE;
        }
    }
    return NDIS_STATUS_SUCCESS;
}

static VOID
evio_net_halt(NDIS_HANDLE ctx, NDIS_HALT_ACTION action)
{
    PEVIO_NET_ADAPTER a = (PEVIO_NET_ADAPTER)ctx;
    (void)action;
    if (a->poll_thread_started) {
        InterlockedExchange(&a->stop_poll, 1);
        KeWaitForSingleObject(a->poll_thread, Executive, KernelMode, FALSE, NULL);
        ObDereferenceObject(a->poll_thread);
        a->poll_thread = NULL;
        a->poll_thread_started = FALSE;
    }
    evio_net_port_free_all(a);
    if (a->RecvNblPool != NULL) {
        NdisFreeNetBufferListPool(a->RecvNblPool);
        a->RecvNblPool = NULL;
    }
    evio_net_hw_stop(a);
    NdisFreeMemoryWithTag(a, 'tvnE');
}

static VOID
evio_net_pause(NDIS_HANDLE ctx, PNDIS_MINIPORT_PAUSE_PARAMETERS params)
{
    (void)ctx;
    (void)params;
}

static NDIS_STATUS
evio_net_restart(NDIS_HANDLE ctx, PNDIS_MINIPORT_RESTART_PARAMETERS params)
{
    (void)ctx;
    (void)params;
    return NDIS_STATUS_SUCCESS;
}

static NDIS_STATUS
evio_net_oid_request(NDIS_HANDLE ctx, PNDIS_OID_REQUEST req)
{
    PEVIO_NET_ADAPTER a = (PEVIO_NET_ADAPTER)ctx;
    NDIS_STATUS st = NDIS_STATUS_NOT_SUPPORTED;
    switch (req->RequestType) {
    case NdisRequestQueryInformation:
        st = evio_net_query(a, req);
        break;
    case NdisRequestSetInformation:
        st = evio_net_set(a, req);
        break;
    case NdisRequestQueryStatistics:
        st = evio_net_query(a, req);
        break;
    default:
        st = NDIS_STATUS_NOT_SUPPORTED;
        break;
    }
    /* NDIS 6 miniports complete OID requests synchronously by returning the status;
     * NdisM*InformationComplete is only for asynchronous completion and dereferences a
     * handler that does not exist on an NDIS 6 miniport. */
    (void)a;
    return st;
}

static VOID
evio_net_cancel_oid(NDIS_HANDLE ctx, PVOID req_id)
{
    (void)ctx;
    (void)req_id;
}

static VOID
evio_net_device_pnp(NDIS_HANDLE ctx, PNET_DEVICE_PNP_EVENT ev, ULONG port)
{
    (void)ctx; (void)ev; (void)port;
}

static VOID
evio_net_shutdown(NDIS_HANDLE ctx, NDIS_SHUTDOWN_ACTION action)
{
    (void)ctx;
    (void)action;
}

static BOOLEAN
evio_net_check_hang(NDIS_HANDLE ctx)
{
    (void)ctx;
    return FALSE;
}

static NDIS_STATUS
evio_net_reset(NDIS_HANDLE ctx, PBOOLEAN addressing)
{
    (void)ctx;
    if (addressing) *addressing = FALSE;
    return NDIS_STATUS_SUCCESS;
}

static NDIS_HANDLE evio_net_driver_handle;

static VOID
evio_net_driver_unload(PDRIVER_OBJECT drv)
{
    (void)drv;
    if (evio_net_driver_handle != NULL) {
        NdisMDeregisterMiniportDriver(evio_net_driver_handle);
        evio_net_driver_handle = NULL;
    }
}

static NDIS_MINIPORT_DRIVER_CHARACTERISTICS evio_net_chars;

NTSTATUS
DriverEntry(PDRIVER_OBJECT driver, PUNICODE_STRING regpath)
{
    NDIS_STATUS st;

    RtlZeroMemory(&evio_net_chars, sizeof(evio_net_chars));
    evio_net_chars.Header.Type = NDIS_OBJECT_TYPE_MINIPORT_DRIVER_CHARACTERISTICS;
    evio_net_chars.Header.Revision = NDIS_MINIPORT_DRIVER_CHARACTERISTICS_REVISION_2;
    evio_net_chars.Header.Size = NDIS_SIZEOF_MINIPORT_DRIVER_CHARACTERISTICS_REVISION_2;
    evio_net_chars.MajorNdisVersion = 6;
    evio_net_chars.MinorNdisVersion = 30;
    evio_net_chars.MajorDriverVersion = 1;
    evio_net_chars.MinorDriverVersion = 0;
    evio_net_chars.InitializeHandlerEx = evio_net_initialize;
    evio_net_chars.HaltHandlerEx = evio_net_halt;
    evio_net_chars.UnloadHandler = evio_net_driver_unload;
    evio_net_chars.PauseHandler = evio_net_pause;
    evio_net_chars.RestartHandler = evio_net_restart;
    evio_net_chars.OidRequestHandler = evio_net_oid_request;
    evio_net_chars.SendNetBufferListsHandler = evio_net_send_nbls;
    evio_net_chars.ReturnNetBufferListsHandler = evio_net_return_send;
    evio_net_chars.CancelSendHandler = evio_net_cancel_send;
    evio_net_chars.CheckForHangHandlerEx = evio_net_check_hang;
    evio_net_chars.ResetHandlerEx = evio_net_reset;
    evio_net_chars.DevicePnPEventNotifyHandler = evio_net_device_pnp;
    evio_net_chars.ShutdownHandlerEx = evio_net_shutdown;
    evio_net_chars.CancelOidRequestHandler = evio_net_cancel_oid;

    st = NdisMRegisterMiniportDriver(driver, regpath, NULL, &evio_net_chars, &evio_net_driver_handle);
    if (st != NDIS_STATUS_SUCCESS)
        return st;
    return STATUS_SUCCESS;
}
