#ifndef EVIO_NET_HW_H
#define EVIO_NET_HW_H

#include <ntddk.h>
#ifndef NDIS_MINIPORT_DRIVER
#define NDIS_MINIPORT_DRIVER 1
#define NDIS630_MINIPORT 1
#define NDIS_WDM 1
#endif
#include <ndis.h>

#include <stdint.h>
#include <stddef.h>

#include "evcore_abi.h"

/* Hardware glue for the NDIS miniport: PCI config + BAR mapping + DMA + the Rust core. */
typedef struct _EVIO_NET_ADAPTER {
    NDIS_HANDLE MiniportAdapterHandle;
    NDIS_HANDLE RecvNblPool;
    ULONG Bus;
    ULONG Slot;
    void *bars[6];
    ULONG bar_sizes[6];
    struct BarMap barmap;
    struct HalTable hal;
    int net_inst;
    UCHAR mac[6];
    int link_up;
    int ready;
    UCHAR cfg[256];
    volatile LONG tx_frames;
    volatile LONG rx_frames;
    volatile LONG tx_bytes;
    volatile LONG rx_bytes;
    volatile LONG tx_errors;
    volatile LONG rx_errors;
    ULONG packet_filter;
    UCHAR txq[16][2048];
    ULONG txq_len[16];
    volatile LONG txq_head;
    volatile LONG txq_tail;
    PVOID poll_thread;
    BOOLEAN poll_thread_started;
    volatile LONG stop_poll;
} EVIO_NET_ADAPTER, *PEVIO_NET_ADAPTER;

NTSTATUS evio_net_hw_start(PEVIO_NET_ADAPTER a, NDIS_HANDLE adapter_handle);
VOID evio_net_hw_stop(PEVIO_NET_ADAPTER a);
int evio_net_hw_tx(PEVIO_NET_ADAPTER a, const UCHAR *frame, ULONG len);
int evio_net_hw_rx(PEVIO_NET_ADAPTER a, UCHAR *buf, ULONG cap);

#endif
