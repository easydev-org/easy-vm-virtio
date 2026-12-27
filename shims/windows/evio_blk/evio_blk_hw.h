#ifndef EVIO_BLK_HW_H
#define EVIO_BLK_HW_H

#include <ntddk.h>
#include <storport.h>

#include <stdint.h>
#include <stddef.h>

#include "evcore_abi.h"

typedef struct _EVIO_BLK_ADAPTER {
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
} EVIO_BLK_ADAPTER, *PEVIO_BLK_ADAPTER;

NTSTATUS evio_blk_hw_start(PEVIO_BLK_ADAPTER a, PVOID stor_ext, ULONG bus, ULONG slot);
VOID evio_blk_hw_stop(PEVIO_BLK_ADAPTER a);
BOOLEAN evio_blk_hw_read(PEVIO_BLK_ADAPTER a, UINT64 lba, PVOID buf, ULONG bytes);
BOOLEAN evio_blk_hw_write(PEVIO_BLK_ADAPTER a, UINT64 lba, PVOID buf, ULONG bytes);
BOOLEAN evio_blk_hw_flush(PEVIO_BLK_ADAPTER a);

#endif
