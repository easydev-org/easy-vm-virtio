/*
 * evio_gpu_hw.h — virtio-gpu 2D device glue for the Windows EvioGpu WDDM display-only driver.
 *
 * The driver shares the portable Rust virtio core (crates/virtio-core) with the other shims via
 * the C ABI in shims/common/evcore_abi.h (virtio_gpu_*).  This header only holds the OS glue:
 * PCI config space through the DXGKRNL_INTERFACE callbacks, BAR mapping via DxgkCbMapMemory, and
 * the HalTable the Rust core needs for MMIO + DMA.
 */
#ifndef _EVIO_GPU_HW_H_
#define _EVIO_GPU_HW_H_

#include <ntddk.h>
#include <dispmprt.h>
#include <stdint.h>
#include <stddef.h>
#include "evcore_abi.h"

/* virtio-gpu modern PCI function (1af4:1050, revision 1) */
#define EVIO_GPU_VENDOR_ID     0x1af4
#define EVIO_GPU_DEVICE_ID     0x1050
#define EVIO_GPU_CLASS_DISPLAY 0x03
#define EVIO_GPU_SUBCLASS      0x80

/* Default scanout mode when the host does not report one. */
#define EVIO_GPU_DEFAULT_W     1024
#define EVIO_GPU_DEFAULT_H     768

/* Extra C ABI from the Rust virtio-gpu core (beyond shims/common/evcore_abi.h). */
extern UINT64 virtio_gpu_framebuffer_phys(void);

struct EvioGpuHw {
    const DXGKRNL_INTERFACE* dxgk;
    HANDLE device_handle;
    struct HalTable hal;
    struct BarMap bars;
    PVOID bar_map[6];
    ULONG bar_len[6];
    UINT32 width;
    UINT32 height;
    UINT32 stride;
    BOOLEAN started;
    /* EVRP SET_DISPLAY desired mode (0 = none). The DMM mode list advertises this mode as the
     * preferred one and the miniport asks the display stack to switch to it via a normal
     * monitor-connect pulse; CommitVidPn then resizes the virtio-gpu scanout to the pinned mode. */
    UINT32 want_w;
    UINT32 want_h;
    /* Called (PASSIVE) after the host requested a new preferred mode. */
    VOID (*mode_req_cb)(VOID* ctx);
    VOID* mode_req_ctx;
};

/* PCI config access through DxgkCbReadDeviceSpace / DxgkCbWriteDeviceSpace. */
static inline UINT32 evio_gpu_cfg_read32(struct EvioGpuHw* hw, ULONG off)
{
    UINT32 v = 0;
    ULONG got = 0;
    hw->dxgk->DxgkCbReadDeviceSpace(hw->device_handle, DXGK_WHICHSPACE_CONFIG,
                                    &v, off, sizeof(v), &got);
    return v;
}

static inline UINT16 evio_gpu_cfg_read16(struct EvioGpuHw* hw, ULONG off)
{
    UINT16 v = 0;
    ULONG got = 0;
    hw->dxgk->DxgkCbReadDeviceSpace(hw->device_handle, DXGK_WHICHSPACE_CONFIG,
                                    &v, off, sizeof(v), &got);
    return v;
}

static inline VOID evio_gpu_cfg_write16(struct EvioGpuHw* hw, ULONG off, UINT16 v)
{
    ULONG wrote = 0;
    hw->dxgk->DxgkCbWriteDeviceSpace(hw->device_handle, DXGK_WHICHSPACE_CONFIG,
                                     &v, off, sizeof(v), &wrote);
}

/* HalTable callbacks over the mapped BARs in hw->bars (BAR index is embedded in the address). */
static inline
UINT8 evio_gpu_mmio_r8(VOID* ctx, size_t a) { (VOID)ctx; return *(volatile UINT8*)a; }
static inline
VOID evio_gpu_mmio_w8(VOID* ctx, size_t a, UINT8 v) { (VOID)ctx; *(volatile UINT8*)a = v; }
static inline
UINT16 evio_gpu_mmio_r16(VOID* ctx, size_t a) { (VOID)ctx; return *(volatile UINT16*)a; }
static inline
VOID evio_gpu_mmio_w16(VOID* ctx, size_t a, UINT16 v) { (VOID)ctx; *(volatile UINT16*)a = v; }
static inline
UINT32 evio_gpu_mmio_r32(VOID* ctx, size_t a) { (VOID)ctx; return *(volatile UINT32*)a; }
static inline
VOID evio_gpu_mmio_w32(VOID* ctx, size_t a, UINT32 v) { (VOID)ctx; *(volatile UINT32*)a = v; }

VOID EvioGpuCreateControlDevice(PDRIVER_OBJECT driver);
struct EvioGpuHw* evio_gpu_hw_create(const DXGKRNL_INTERFACE* dxgk, HANDLE dev_handle);
VOID evio_gpu_hw_destroy(struct EvioGpuHw* hw);
BOOLEAN evio_gpu_hw_start(struct EvioGpuHw* hw);
VOID evio_gpu_hw_stop(struct EvioGpuHw* hw);
int32_t evio_gpu_hw_resize(struct EvioGpuHw* hw, UINT32 w, UINT32 h);
/* Flush `rects` dirty rectangles (in pixels) from the virtio-gpu framebuffer to the host. */
int32_t evio_gpu_hw_flush_rects(struct EvioGpuHw* hw, const RECT* rects, ULONG count);

#endif /* _EVIO_GPU_HW_H_ */
