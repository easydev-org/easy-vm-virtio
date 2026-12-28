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

#define EVIO_NET_MAX_PORTS 8

/* Phase H: one hot-added port on the shared virtio-net controller (port 0 is the
 * default NDIS port owned by the adapter itself). */
typedef struct _EVIO_NET_PORT {
    UINT32 id;
    UINT8 mac[6];
    int present;
    int active;
    NDIS_PORT_CHARACTERISTICS chars;
    volatile LONG packet_filter;
    volatile LONG rx_frames;
    volatile LONG rx_bytes;
} EVIO_NET_PORT, *PEVIO_NET_PORT;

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
    EVIO_NET_PORT ports[EVIO_NET_MAX_PORTS];
} EVIO_NET_ADAPTER, *PEVIO_NET_ADAPTER;

NTSTATUS evio_net_hw_start(PEVIO_NET_ADAPTER a, NDIS_HANDLE adapter_handle);
VOID evio_net_hw_stop(PEVIO_NET_ADAPTER a);
int evio_net_hw_tx(PEVIO_NET_ADAPTER a, const UCHAR *frame, ULONG len);
int evio_net_hw_rx(PEVIO_NET_ADAPTER a, UCHAR *buf, ULONG cap);

/* Phase H: port table helpers shared by the control device and the poll thread. */
PEVIO_NET_ADAPTER evio_net_hw_active(void);
PEVIO_NET_PORT evio_net_port_by_id(PEVIO_NET_ADAPTER a, UINT32 id);
PEVIO_NET_PORT evio_net_port_by_rx_mac(PEVIO_NET_ADAPTER a, const UCHAR *frame, ULONG len);
INT32 evio_net_port_add(PEVIO_NET_ADAPTER a, UINT32 id, const UCHAR *mac);
INT32 evio_net_port_remove(PEVIO_NET_ADAPTER a, UINT32 id);
VOID evio_net_port_free_all(PEVIO_NET_ADAPTER a);
VOID evio_net_ctl_create(PVOID driver_obj);

#endif
