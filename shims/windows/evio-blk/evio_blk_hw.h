#ifndef EVIO_BLK_HW_H
#define EVIO_BLK_HW_H

#include <ntddk.h>
#include <storport.h>

#include <stdint.h>
#include <stddef.h>

#include "evcore_abi.h"

#define EVIO_BLK_MAX_LUNS 8

typedef struct _EVIO_BLK_VOL {
    UINT32 id;          /* evio volume id (0 = default LUN 0, 1..7 = hot-added) */
    UINT64 sectors;
    UINT8 read_only;
    UINT8 present;
} EVIO_BLK_VOL;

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
    /* Phase G: per-LUN volume table (LUN 0 = default disk; LUN N = evio volume N). */
    EVIO_BLK_VOL vols[EVIO_BLK_MAX_LUNS];
    PVOID driver_obj;   /* our own driver object (for the control device) */
    /* BAR resources copied from PORT_CONFIGURATION_INFORMATION.AccessRanges (HwFindAdapter). */
    UINT64 range_start[6];
    ULONG range_len[6];
    int n_ranges;
    /* Uncached extension reserved in HwFindAdapter (StorPortGetUncachedExtension): contiguous,
     * physically addressable at boot when MmAllocateContiguousMemory fails. */
    PVOID uncached_va;
    UINT64 uncached_pa;
    ULONG uncached_len;
    ULONG uncached_used;
    /* Serializes virtqueue access: StorSynchronizeFullDuplex lets StorPort call HwStartIo
     * concurrently, but the virtio-blk core has a single in-flight request. */
    KSPIN_LOCK io_lock;
} EVIO_BLK_ADAPTER, *PEVIO_BLK_ADAPTER;

NTSTATUS evio_blk_hw_start(PEVIO_BLK_ADAPTER a, PVOID stor_ext, ULONG bus, ULONG slot);
VOID evio_blk_hw_stop(PEVIO_BLK_ADAPTER a);
BOOLEAN evio_blk_hw_read(PEVIO_BLK_ADAPTER a, UINT64 lba, PVOID buf, ULONG bytes);
BOOLEAN evio_blk_hw_write(PEVIO_BLK_ADAPTER a, UINT64 lba, PVOID buf, ULONG bytes);
BOOLEAN evio_blk_hw_flush(PEVIO_BLK_ADAPTER a);
/* Phase G: LUN-aware I/O on the virtio-blk core (volume id in the request header reserved). */
BOOLEAN evio_blk_hw_read_lun(PEVIO_BLK_ADAPTER a, UINT32 lun, UINT64 lba, PVOID buf, ULONG bytes);
BOOLEAN evio_blk_hw_write_lun(PEVIO_BLK_ADAPTER a, UINT32 lun, UINT64 lba, PVOID buf, ULONG bytes);
BOOLEAN evio_blk_hw_flush_lun(PEVIO_BLK_ADAPTER a, UINT32 lun);
/* Phase G: volume table management + bus-change notification. */
PEVIO_BLK_ADAPTER evio_blk_hw_active(void);
BOOLEAN evio_blk_hw_lun_present(PEVIO_BLK_ADAPTER a, UINT32 lun, UINT64 *sectors, UINT8 *ro);
INT32 evio_blk_hw_volume_add(UINT32 id, UINT64 sectors, UINT8 read_only);
INT32 evio_blk_hw_volume_remove(UINT32 id);
VOID evio_blk_hw_notify_change(PEVIO_BLK_ADAPTER a);
VOID evio_blk_ctl_create(PVOID driver_obj);

#endif
