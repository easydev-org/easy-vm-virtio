#ifndef EVBLK_HW_H
#define EVBLK_HW_H

#include <ntddk.h>
#include <storport.h>

#include <stdint.h>
#include <stddef.h>

#include "evcore_abi.h"

typedef struct _EVBLK_ADAPTER {
    PVOID StorExt;
    ULONG Bus;
    ULONG Slot;
    void *bars[6];
    ULONG bar_sizes[6];
    struct BarMap barmap;
    struct HalTable hal;
    int virtio_inst;
    UINT64 capacity_sectors;
    UINT32 sector_size;
    int ready;
    UCHAR cfg[256];
} EVBLK_ADAPTER, *PEVBLK_ADAPTER;

NTSTATUS evblk_hw_start(PEVBLK_ADAPTER a, PVOID stor_ext, ULONG bus, ULONG slot);
VOID evblk_hw_stop(PEVBLK_ADAPTER a);
BOOLEAN evblk_hw_read(PEVBLK_ADAPTER a, UINT64 lba, PVOID buf, ULONG bytes);
BOOLEAN evblk_hw_write(PEVBLK_ADAPTER a, UINT64 lba, PVOID buf, ULONG bytes);
BOOLEAN evblk_hw_flush(PEVBLK_ADAPTER a);

#endif
